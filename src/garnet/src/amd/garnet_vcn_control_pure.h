#ifndef GARNET_VCN_CONTROL_PURE_H
#define GARNET_VCN_CONTROL_PURE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GARNET_ACT_VCN_CONTROL 116u

#define GARNET_VCNCTL_SUBCMD_SHIFT 56u
#define GARNET_VCNCTL_VAL_MASK     ((1ULL << GARNET_VCNCTL_SUBCMD_SHIFT) - 1ULL)

#define GARNET_VCNCTL_STATUS        0u
#define GARNET_VCNCTL_PREFIX        1u
#define GARNET_VCNCTL_WORKLOAD      2u
#define GARNET_VCNCTL_VT_ENABLE     3u
#define GARNET_VCNCTL_VT_XPC_MMAP   4u
#define GARNET_VCNCTL_VCN_PROBE     5u
#define GARNET_VCNCTL_APP_SEL_STATS 6u
#define GARNET_VCNCTL_VT_DENY_ADD   7u
#define GARNET_VCNCTL_VT_DENY_REM   8u
#define GARNET_VCNCTL_VT_DENY_CLEAR 9u
#define GARNET_VCNCTL_VT_DENY_LIST  10u

#define GARNET_VCN_PREFIX_LEGACY39_ENG17 0u
#define GARNET_VCN_PREFIX_TRIM24_ENG17   1u
#define GARNET_VCN_PREFIX_TRIM24_ENG01   2u
#define GARNET_VCN_PREFIX_ZERO_CLEAN     3u

#define GARNET_VCN_PROBE_FENCE_ONLY   0u
#define GARNET_VCN_PROBE_PREFIX_FENCE 1u
#define GARNET_VCN_PROBE_ITERS        50u
#define GARNET_VCN_PROBE_PACE_MS      5u
#define GARNET_VCN_PROBE_STALL_US     20000u

#define GARNET_SMU_WORKLOAD_DEFAULT 0x01u
#define GARNET_SMU_WORKLOAD_VIDEO   0x09u

#define GARNET_VCN_DCLK0_FALLBACK_MHZ 1000u
#define GARNET_VCN_DCLK0_MAX_CAP_MHZ  2000u
#define GARNET_VCN_VCLK0_FALLBACK_MHZ 1500u
#define GARNET_VCN_VCLK0_MAX_CAP_MHZ  2500u

#define GARNET_VT_DENY_MAX      64u
#define GARNET_VT_DENY_PER_PAGE 8u
#define GARNET_VT_DENY_PAGES    (GARNET_VT_DENY_MAX / GARNET_VT_DENY_PER_PAGE)
#define GARNET_VT_PROC_NAME_MAX 32u

#define GARNET_MMHUB_FAULT_STATUS_LO 0x04f0u
#define GARNET_MMHUB_FAULT_STATUS_HI 0x04f1u
#define GARNET_MMHUB_FAULT_ADDR_LO   0x04f2u
#define GARNET_MMHUB_FAULT_ADDR_HI   0x04f3u

static inline uint64_t garnet_vcnctl_pack(uint32_t subcmd, uint64_t val) {
    return ((uint64_t)(subcmd & 0xFFu) << GARNET_VCNCTL_SUBCMD_SHIFT) | (val & GARNET_VCNCTL_VAL_MASK);
}

static inline uint32_t garnet_vcnctl_subcmd(uint64_t arg) {
    return (uint32_t)(arg >> GARNET_VCNCTL_SUBCMD_SHIFT);
}

static inline uint64_t garnet_vcnctl_val(uint64_t arg) {
    return arg & GARNET_VCNCTL_VAL_MASK;
}

static inline int garnet_vcnctl_arg_ok(uint64_t arg) {
    const uint32_t sub = garnet_vcnctl_subcmd(arg);
    const uint64_t val = garnet_vcnctl_val(arg);
    switch (sub) {
    case GARNET_VCNCTL_STATUS:
    case GARNET_VCNCTL_VT_DENY_CLEAR:
        return val == 0ULL;
    case GARNET_VCNCTL_PREFIX:
        return val <= GARNET_VCN_PREFIX_ZERO_CLEAN;
    case GARNET_VCNCTL_WORKLOAD:
    case GARNET_VCNCTL_VT_ENABLE:
    case GARNET_VCNCTL_VT_XPC_MMAP:
    case GARNET_VCNCTL_VCN_PROBE:
    case GARNET_VCNCTL_APP_SEL_STATS:
        return val <= 1ULL;
    case GARNET_VCNCTL_VT_DENY_ADD:
    case GARNET_VCNCTL_VT_DENY_REM:
        return val != 0ULL;
    case GARNET_VCNCTL_VT_DENY_LIST:
        return val < GARNET_VT_DENY_PAGES;
    default:
        return 0;
    }
}

/* 56-bit FNV-1a key over up to 32 chars (matches XNU proc_best_name p_name width; 0 = empty slot). */
static inline uint64_t garnet_vt_proc_key(const char *name) {
    uint64_t h = 0xcbf29ce484222325ULL;
    if (name != NULL) {
        for (uint32_t i = 0; i < GARNET_VT_PROC_NAME_MAX && name[i] != '\0'; ++i) {
            h ^= (uint8_t)name[i];
            h *= 0x100000001b3ULL;
        }
    }
    h &= GARNET_VCNCTL_VAL_MASK;
    return h != 0ULL ? h : 1ULL;
}

static inline int garnet_vt_is_windowserver(const char *name) {
    if (name == NULL) return 0;
    static const char ws[] = "WindowServer";
    for (size_t i = 0; ; ++i) {
        if (name[i] != ws[i]) return 0;
        if (ws[i] == '\0') return 1;
    }
}

/* MMHUB invalidation engine index per VCN instance and S_prefix mode (17 = legacy host engine, 0/1 = dedicated VCN). */
static inline uint32_t garnet_vcn_prefix_engine(uint32_t prefixMode, uint32_t vcnInstance, uint32_t gartEngine) {
    if (prefixMode >= GARNET_VCN_PREFIX_TRIM24_ENG01 && vcnInstance <= 1u) {
        return vcnInstance;
    }
    return gartEngine;
}

typedef struct garnet_vcn_prefix_plan {
    uint32_t engine;
    uint8_t  prefix_kind;       /* 0 = 0-dw, 1 = 24-dw trimmed, 2 = 39-dw full */
    uint8_t  write_host_bounds; /* 1 = program START/END via host MMIO before ring submit */
    uint8_t  write_host_cntl;   /* 1 = write cntl_native(cur) and verify readback */
    uint8_t  cntl_repaired;     /* 1 = unexpected ENABLE==0 / geometry drift repaired */
} garnet_vcn_prefix_plan_t;

#define GARNET_VCN_PREFIX_KIND_NONE0  0u
#define GARNET_VCN_PREFIX_KIND_TRIM24 1u
#define GARNET_VCN_PREFIX_KIND_FULL39 2u

static inline garnet_vcn_prefix_plan_t garnet_vcn_make_prefix_plan(
    uint32_t prefixMode, uint32_t vcnInstance, uint32_t gartEngine,
    int grantRebind, int grantFlush, int cntlEnabledAndNative) {
    garnet_vcn_prefix_plan_t p;
    p.engine = garnet_vcn_prefix_engine(prefixMode, vcnInstance, gartEngine);
    p.cntl_repaired = (!grantRebind && !cntlEnabledAndNative) ? 1u : 0u;
    const int needRebind = grantRebind || !cntlEnabledAndNative;
    p.write_host_cntl = (prefixMode == GARNET_VCN_PREFIX_LEGACY39_ENG17 || needRebind) ? 1u : 0u;
    if (prefixMode == GARNET_VCN_PREFIX_LEGACY39_ENG17) {
        p.prefix_kind = GARNET_VCN_PREFIX_KIND_FULL39;
        p.write_host_bounds = 0u;
    } else if (prefixMode == GARNET_VCN_PREFIX_TRIM24_ENG17 || prefixMode == GARNET_VCN_PREFIX_TRIM24_ENG01) {
        p.prefix_kind = GARNET_VCN_PREFIX_KIND_TRIM24;
        p.write_host_bounds = needRebind ? 1u : 0u;
    } else {
        p.write_host_bounds = needRebind ? 1u : 0u;
        p.prefix_kind = (needRebind || grantFlush) ? GARNET_VCN_PREFIX_KIND_TRIM24 : GARNET_VCN_PREFIX_KIND_NONE0;
    }
    return p;
}

typedef struct garnet_vcn_workload_state {
    uint32_t applied_mask;
    uint8_t  dirty;
} garnet_vcn_workload_state_t;

static inline void garnet_vcn_workload_init(garnet_vcn_workload_state_t *st) {
    st->applied_mask = GARNET_SMU_WORKLOAD_DEFAULT;
    st->dirty = 0u;
}

static inline uint32_t garnet_vcn_workload_desired(int switchOn, int anyPowerUnconfirmed, int suspended) {
    return (switchOn && anyPowerUnconfirmed && !suspended)
        ? GARNET_SMU_WORKLOAD_VIDEO
        : GARNET_SMU_WORKLOAD_DEFAULT;
}

/* Returns 1 and writes *maskOut when an SMU SetWorkloadMask message is required; 0 if already in sync. */
static inline int garnet_vcn_workload_next(const garnet_vcn_workload_state_t *st,
                                           int switchOn, int anyPowerUnconfirmed, int suspended,
                                           uint32_t *maskOut) {
    const uint32_t want = garnet_vcn_workload_desired(switchOn, anyPowerUnconfirmed, suspended);
    if (!st->dirty && st->applied_mask == want) {
        if (maskOut) *maskOut = want;
        return 0;
    }
    if (maskOut) *maskOut = want;
    return 1;
}

static inline void garnet_vcn_workload_commit(garnet_vcn_workload_state_t *st, uint32_t sentMask, int ok) {
    if (ok) {
        st->applied_mask = sentMask;
        st->dirty = 0u;
    } else {
        st->dirty = 1u;
    }
}

static inline void garnet_vcn_workload_on_resume(garnet_vcn_workload_state_t *st, int switchOn) {
    /* Hardware resets workload profile across S3; re-sync only when switch is ON or last applied wasn't default. */
    if (switchOn || st->applied_mask != GARNET_SMU_WORKLOAD_DEFAULT) {
        st->dirty = 1u;
    }
}

/* Default VideoToolbox routing ON unless boot-arg garnet-vt=0 explicitly disables it. */
static inline uint32_t garnet_vt_boot_default(int present, uint32_t value) {
    return (present && value == 0u) ? 0u : 1u;
}

/* VCN 5.0 DF C-state allow (SMU 0x3B) and DCLK0/VCLK0 soft-min floor state machine.
 * Invariant: power-down, error, suspend/quiesce, and teardown always restore
 * DF C-state allow = 1 and release DCLK0/VCLK0 soft-min = 0. */
typedef struct garnet_vcn_perf_hint_state {
    uint8_t  df_cstate_disallowed;
    uint8_t  dirty;
    uint16_t applied_dclk0_mhz;
    uint16_t queried_dclk0_mhz;
    uint16_t applied_vclk0_mhz;
    uint16_t queried_vclk0_mhz;
} garnet_vcn_perf_hint_state_t;

typedef struct garnet_vcn_perf_hint_action {
    uint8_t  send_df_cstate;
    uint8_t  df_cstate_allow;
    uint8_t  send_dclk0_min;
    uint16_t dclk0_min_mhz;
    uint8_t  send_vclk0_min;
    uint16_t vclk0_min_mhz;
} garnet_vcn_perf_hint_action_t;

static inline void garnet_vcn_perf_hint_init(garnet_vcn_perf_hint_state_t *st) {
    st->df_cstate_disallowed = 0u;
    st->dirty = 0u;
    st->applied_dclk0_mhz = 0u;
    st->queried_dclk0_mhz = 0u;
    st->applied_vclk0_mhz = 0u;
    st->queried_vclk0_mhz = 0u;
}

static inline uint16_t garnet_vcn_perf_hint_active_dclk_mhz(uint32_t queriedMhz) {
    if (queriedMhz >= 100u && queriedMhz <= 5000u) {
        return (uint16_t)(queriedMhz > GARNET_VCN_DCLK0_MAX_CAP_MHZ
                              ? GARNET_VCN_DCLK0_MAX_CAP_MHZ
                              : queriedMhz);
    }
    return (uint16_t)GARNET_VCN_DCLK0_FALLBACK_MHZ;
}

static inline uint16_t garnet_vcn_perf_hint_active_vclk_mhz(uint32_t queriedMhz) {
    if (queriedMhz >= 100u && queriedMhz <= 5000u) {
        return (uint16_t)(queriedMhz > GARNET_VCN_VCLK0_MAX_CAP_MHZ
                              ? GARNET_VCN_VCLK0_MAX_CAP_MHZ
                              : queriedMhz);
    }
    return (uint16_t)GARNET_VCN_VCLK0_FALLBACK_MHZ;
}

static inline garnet_vcn_perf_hint_action_t garnet_vcn_perf_hint_plan(
    const garnet_vcn_perf_hint_state_t *st, int anyActive, int suspended, int forceRestore) {
    garnet_vcn_perf_hint_action_t act;
    act.send_df_cstate = 0u;
    act.df_cstate_allow = 1u;
    act.send_dclk0_min = 0u;
    act.dclk0_min_mhz = 0u;
    act.send_vclk0_min = 0u;
    act.vclk0_min_mhz = 0u;
    const int wantActive = (anyActive && !suspended && !forceRestore) ? 1 : 0;
    if (wantActive) {
        const uint16_t wantDclk = garnet_vcn_perf_hint_active_dclk_mhz(st->queried_dclk0_mhz);
        const uint16_t wantVclk = garnet_vcn_perf_hint_active_vclk_mhz(st->queried_vclk0_mhz);
        act.df_cstate_allow = 0u;
        act.dclk0_min_mhz = wantDclk;
        act.vclk0_min_mhz = wantVclk;
        act.send_df_cstate = (st->dirty || !st->df_cstate_disallowed) ? 1u : 0u;
        act.send_dclk0_min = (st->dirty || st->applied_dclk0_mhz != wantDclk) ? 1u : 0u;
        act.send_vclk0_min = (st->dirty || st->applied_vclk0_mhz != wantVclk) ? 1u : 0u;
    } else {
        act.df_cstate_allow = 1u;
        act.dclk0_min_mhz = 0u;
        act.vclk0_min_mhz = 0u;
        act.send_df_cstate = (forceRestore || st->dirty || st->df_cstate_disallowed) ? 1u : 0u;
        act.send_dclk0_min = (forceRestore || st->dirty || st->applied_dclk0_mhz != 0u) ? 1u : 0u;
        act.send_vclk0_min = (forceRestore || st->dirty || st->applied_vclk0_mhz != 0u) ? 1u : 0u;
    }
    return act;
}

static inline void garnet_vcn_perf_hint_commit_v2(garnet_vcn_perf_hint_state_t *st,
                                                  garnet_vcn_perf_hint_action_t act,
                                                  int dfOk, int dclkOk, int vclkOk) {
    int anyFail = 0;
    if (act.send_df_cstate) {
        if (dfOk) {
            st->df_cstate_disallowed = act.df_cstate_allow ? 0u : 1u;
        } else {
            /* Conservatively keep disallowed set so power-down/teardown still sends allow=1. */
            st->df_cstate_disallowed = 1u;
            anyFail = 1;
        }
    }
    if (act.send_dclk0_min) {
        if (dclkOk) {
            st->applied_dclk0_mhz = act.dclk0_min_mhz;
        } else {
            if (act.dclk0_min_mhz != 0u) st->applied_dclk0_mhz = act.dclk0_min_mhz;
            anyFail = 1;
        }
    }
    if (act.send_vclk0_min) {
        if (vclkOk) {
            st->applied_vclk0_mhz = act.vclk0_min_mhz;
        } else {
            if (act.vclk0_min_mhz != 0u) st->applied_vclk0_mhz = act.vclk0_min_mhz;
            anyFail = 1;
        }
    }
    st->dirty = anyFail ? 1u : 0u;
}

static inline void garnet_vcn_perf_hint_commit(garnet_vcn_perf_hint_state_t *st,
                                               garnet_vcn_perf_hint_action_t act,
                                               int dfOk, int dclkOk) {
    garnet_vcn_perf_hint_commit_v2(st, act, dfOk, dclkOk, dclkOk);
}

static inline void garnet_vcn_perf_hint_on_resume(garnet_vcn_perf_hint_state_t *st) {
    st->queried_dclk0_mhz = 0u;
    st->queried_vclk0_mhz = 0u;
    if (st->df_cstate_disallowed || st->applied_dclk0_mhz != 0u || st->applied_vclk0_mhz != 0u) {
        st->dirty = 1u;
    }
}

typedef struct garnet_vcn_page_spans {
    uint32_t count;
    uint32_t off[2];
    uint32_t len[2];
} garnet_vcn_page_spans_t;

enum { GARNET_VCN_IB_SLOTS = 4u };

typedef struct garnet_vcn_ib_ring {
    uint32_t next_slot;
    uint64_t slot_seq[GARNET_VCN_IB_SLOTS];
} garnet_vcn_ib_ring_t;

static inline void garnet_vcn_ib_ring_reset(garnet_vcn_ib_ring_t *r) {
    if (!r) return;
    r->next_slot = 0u;
    for (uint32_t i = 0u; i < GARNET_VCN_IB_SLOTS; ++i) r->slot_seq[i] = 0ull;
}

/* Select the next sealed IB staging slot and report the prior VCN sequence that
 * must retire before reuse (0 when the slot is unused or already <= retired_seq). */
static inline uint32_t garnet_vcn_ib_ring_acquire(
    const garnet_vcn_ib_ring_t *r, uint64_t retired_seq, uint64_t *wait_seq_out) {
    const uint32_t slot = r ? (r->next_slot % GARNET_VCN_IB_SLOTS) : 0u;
    const uint64_t prev = r ? r->slot_seq[slot] : 0ull;
    if (wait_seq_out) {
        *wait_seq_out = (prev != 0ull && prev > retired_seq) ? prev : 0ull;
    }
    return slot;
}

static inline void garnet_vcn_ib_ring_commit(
    garnet_vcn_ib_ring_t *r, uint32_t slot, uint64_t vcn_seq) {
    if (!r) return;
    const uint32_t idx = slot % GARNET_VCN_IB_SLOTS;
    r->slot_seq[idx] = vcn_seq;
    r->next_slot = (idx + 1u) % GARNET_VCN_IB_SLOTS;
}

static inline uint64_t garnet_vcn_ib_slot_base_va(
    uint64_t base_va, uint32_t slot, uint32_t arena_pages, uint64_t page_size) {
    return base_va + (uint64_t)(slot % GARNET_VCN_IB_SLOTS) * (uint64_t)arena_pages * page_size;
}

/* Compute exact sub-page byte spans to copy into VRAM for page `pageIdx` given
 * low IB [0, lowBytes) and high descriptor tail [highStart, arenaBytes). */
static inline garnet_vcn_page_spans_t garnet_vcn_arena_page_spans(
    uint32_t pageIdx, uint32_t pageSize, uint32_t lowBytes, uint32_t highStart, uint32_t arenaBytes) {
    garnet_vcn_page_spans_t out;
    out.count = 0u;
    out.off[0] = out.off[1] = 0u;
    out.len[0] = out.len[1] = 0u;
    if (!pageSize || lowBytes > arenaBytes || highStart > arenaBytes) return out;
    const uint32_t pageStart = pageIdx * pageSize;
    if (pageStart >= arenaBytes) return out;
    const uint32_t pageEnd = (pageStart + pageSize <= arenaBytes) ? (pageStart + pageSize) : arenaBytes;

    const uint32_t lo0 = pageStart;
    const uint32_t hi0 = lowBytes < pageEnd ? lowBytes : pageEnd;
    const int has0 = lo0 < hi0;

    const uint32_t lo1 = highStart > pageStart ? highStart : pageStart;
    const uint32_t hi1 = pageEnd;
    const int has1 = highStart < arenaBytes && lo1 < hi1;

    if (has0 && has1 && hi0 >= lo1) {
        out.count = 1u;
        out.off[0] = lo0 - pageStart;
        out.len[0] = hi1 - lo0;
        return out;
    }
    if (has0) {
        out.off[out.count] = lo0 - pageStart;
        out.len[out.count] = hi0 - lo0;
        ++out.count;
    }
    if (has1) {
        out.off[out.count] = lo1 - pageStart;
        out.len[out.count] = hi1 - lo1;
        ++out.count;
    }
    return out;
}

/* Read-only MMHUB diagnostic allowlist for READREGS: ENG0/ENG1/ENG17 REQ & ACK plus
 * MMVM_L2_PROTECTION_FAULT_{STATUS,ADDR}_{LO32,HI32}. Reading ENGn_SEM acquires the
 * hardware semaphore and is unconditionally refused. */
static inline int garnet_mmhub_diag_regs_allowed(
    uint64_t mmhubBase, uint32_t eng0Sem, uint32_t eng0Req, uint32_t eng0Ack, uint32_t engDist,
    uint64_t off, uint64_t count) {
    if (!mmhubBase || !eng0Req || !eng0Ack || !engDist || count < 1ULL || count > 16ULL) return 0;
    if (off < mmhubBase) return 0;
    const uint64_t rel = off - mmhubBase;
    if (rel > UINT32_MAX || count - 1ULL > UINT32_MAX - rel) return 0;

    const uint64_t semFirst = eng0Sem;
    const uint64_t semLast = (uint64_t)eng0Sem + 17ULL * engDist;
    const uint64_t req0 = eng0Req;
    const uint64_t req1 = (uint64_t)eng0Req + engDist;
    const uint64_t req17 = (uint64_t)eng0Req + 17ULL * engDist;
    const uint64_t ack0 = eng0Ack;
    const uint64_t ack1 = (uint64_t)eng0Ack + engDist;
    const uint64_t ack17 = (uint64_t)eng0Ack + 17ULL * engDist;

    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t r = rel + i;
        if (eng0Sem && r >= semFirst && r <= semLast) return 0;
        const int isFault = (r >= GARNET_MMHUB_FAULT_STATUS_LO && r <= GARNET_MMHUB_FAULT_ADDR_HI);
        const int isReqAck = (r == req0 || r == req1 || r == req17 ||
                              r == ack0 || r == ack1 || r == ack17);
        if (!isFault && !isReqAck) return 0;
    }
    return 1;
}

typedef struct garnet_vcn_probe_summary {
    uint32_t count;
    uint32_t p50_us;
    uint32_t p95_us;
    uint32_t max_us;
    uint32_t stalls_over_20ms;
} garnet_vcn_probe_summary_t;

static inline garnet_vcn_probe_summary_t garnet_vcn_probe_summarize(const uint32_t *samplesUs, uint32_t count) {
    garnet_vcn_probe_summary_t s;
    s.count = 0u;
    s.p50_us = s.p95_us = s.max_us = s.stalls_over_20ms = 0u;
    if (!samplesUs || !count) return s;
    uint32_t sorted[64];
    if (count > 64u) count = 64u;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t v = samplesUs[i];
        if (v > GARNET_VCN_PROBE_STALL_US) ++s.stalls_over_20ms;
        uint32_t j = i;
        while (j > 0u && sorted[j - 1u] > v) {
            sorted[j] = sorted[j - 1u];
            --j;
        }
        sorted[j] = v;
    }
    s.count = count;
    s.p50_us = sorted[(count - 1u) / 2u];
    s.p95_us = sorted[((count - 1u) * 95u) / 100u];
    s.max_us = sorted[count - 1u];
    return s;
}

#ifdef __cplusplus
} // extern "C"

namespace amdgpu::vcnctl {

enum DenyCode : uint32_t {
    kDenyOk       = 0u,
    kDenyBadArg   = 2u,
    kDenyFull     = 3u,
    kDenyExists   = 4u,
    kDenyNotFound = 5u,
};

inline bool vt_deny_contains(const uint64_t *slots, uint64_t key) {
    if (!key) return false;
    for (uint32_t i = 0; i < GARNET_VT_DENY_MAX; ++i)
        if (__atomic_load_n(&slots[i], __ATOMIC_ACQUIRE) == key) return true;
    return false;
}

inline uint32_t vt_deny_count(const uint64_t *slots) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < GARNET_VT_DENY_MAX; ++i)
        if (__atomic_load_n(&slots[i], __ATOMIC_ACQUIRE) != 0ULL) ++n;
    return n;
}

inline uint32_t vt_deny_add(uint64_t *slots, uint64_t key) {
    if (!key || (key & ~GARNET_VCNCTL_VAL_MASK) != 0ULL) return kDenyBadArg;
    if (vt_deny_contains(slots, key)) return kDenyExists;
    for (uint32_t attempt = 0; attempt < 4u; ++attempt) {
        for (uint32_t i = 0; i < GARNET_VT_DENY_MAX; ++i) {
            uint64_t empty = 0ULL;
            if (!__atomic_compare_exchange_n(&slots[i], &empty, key, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                if (empty == key) return kDenyExists;
                continue;
            }
            for (uint32_t j = 0; j < GARNET_VT_DENY_MAX; ++j) {
                if (j == i || __atomic_load_n(&slots[j], __ATOMIC_ACQUIRE) != key) continue;
                if (j < i) {
                    uint64_t k2 = key;
                    __atomic_compare_exchange_n(&slots[i], &k2, 0ULL, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                    return kDenyExists;
                }
                uint64_t k3 = key;
                __atomic_compare_exchange_n(&slots[j], &k3, 0ULL, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            }
            return kDenyOk;
        }
        if (vt_deny_contains(slots, key)) return kDenyExists;
    }
    return kDenyFull;
}

inline uint32_t vt_deny_remove(uint64_t *slots, uint64_t key) {
    if (!key || (key & ~GARNET_VCNCTL_VAL_MASK) != 0ULL) return kDenyBadArg;
    bool hit = false;
    for (uint32_t i = 0; i < GARNET_VT_DENY_MAX; ++i) {
        uint64_t expected = key;
        if (__atomic_compare_exchange_n(&slots[i], &expected, 0ULL, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            hit = true;
    }
    return hit ? kDenyOk : kDenyNotFound;
}

inline uint32_t vt_deny_clear(uint64_t *slots) {
    for (uint32_t i = 0; i < GARNET_VT_DENY_MAX; ++i)
        (void)__atomic_exchange_n(&slots[i], 0ULL, __ATOMIC_ACQ_REL);
    return kDenyOk;
}

inline bool vt_proc_is_denied(const uint64_t *slots, const char *procName, bool isWsSession) {
    if (isWsSession || garnet_vt_is_windowserver(procName)) return true;
    if (!procName || procName[0] == '\0') return false;
    return vt_deny_contains(slots, garnet_vt_proc_key(procName));
}

} // namespace amdgpu::vcnctl
#endif

#endif /* GARNET_VCN_CONTROL_PURE_H */
