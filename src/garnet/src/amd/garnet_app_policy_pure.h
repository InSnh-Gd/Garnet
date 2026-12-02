//
//  garnet_app_policy_pure.h - the PURE half of GPU-apps stage G4 (kext 0.0.640): ordinary user applications as a third client role, APP (multi-client GPU policy,
//  and the G1 / G2 reviews). No kernel header is included: tests/native_g4_test.cpp compiles this file and drives the very functions the kext calls
//  (amd/native_s1c.cpp, GarnetNativeClient.cpp, GarnetDriver.cpp, GarnetUserClient.cpp).
//
//  DEFAULT ON. Two boot-args, both latched once: garnet-multisession (G2, the session array; =0 disables) AND garnet-apps (this file; =0 disables, WindowServer-only Metal).
//  With either set to =0 nothing here is reachable:
//  the open policy is today's (app_refine passes every caller through), accel action 104 is BadArgument, QueryInfo reports no budget, the close path frees every BO as 0.0.632 did
//  (close_vram_return_ok and the close-time unmap sweep are keyed on apps_on(), i.e. on BOTH latches - garnet-multisession alone does not reach them), and the 0.0.641 rules below
//  (visible-pool cap, WindowServer slot reserve, strike count) are all gated the same way. The one 0.0.641 change that is NOT gated is the rate limit on the "open refused" log line
//  (log_gate_step): it only drops repeated lines of that one message.
//
//  With both ON:
//    * a process with uid >= 501 that is not root (euid != 0: kIOClientPrivilegeAdministrator is "root") is admitted as an APP by default unless on the denylist or struck out (3 strikes).
//      With garnet-apps-allowlist=1 (strict opt-in), the process name must also be on the kernel allow-list (max 32 entries; seeded with kGarnetDefaultAppAllow at latch; managed via accel 104 `appallow`).
//    * an APP session is an ordinary non-WindowServer session: the shared VRAM allowance (G2), the system-memory cap (R4), poisoning and recovery (R2/R3) all apply unchanged. Besides
//      that it never reaches ReadRegs, the scanout set or selectors 15..20 (native_open_policy_pure.h selector_allowed_for_app), and the engine refuses them again by itself
//      (app_call_allowed: defence in depth, so a future dispatch mistake in the client class does not open them).
//    * QueryInfo reports the session's VRAM budget (ABI 1.10, reserved[3..7]): the cap for all non-WindowServer sessions together and what is still available.
//    * Close path of R6: before the session's BOs go, the client class removes every CPU mapping that is still held for the session's visible-VRAM BOs (IOUserClient::
//      removeMappingForDescriptor, unmap_attempts below), so a normal exit or a kill -9 no longer leaves a mapping that pins the range. A visible-VRAM BO whose CPU mapping STILL outlives
//      the closing session after that is NOT returned to the shared pool (close_vram_return_ok): its range is leaked until reboot and stays counted against the budget, so another
//      process can never be handed memory a client can still read and write.
//    * 0.0.641 (review): non-WindowServer sessions together hold at most a cap of the VISIBLE pool (rdna4-appvis=<MiB> 16..128, default 64) and a NO_CPU_ACCESS BO is placed in the hi
//      pool first; one slot is reserved for WindowServer (open_pick); an executable name whose session was blamed for 3 automatic recoveries is refused (strike table).
//
#pragma once
#include <stdint.h>

#include "garnet_multisession_pure.h"
#include "native_open_policy_pure.h"
#include "garnet_boot_default_pure.h"
#include "garnet_latch_pure.h"
#include "../GarnetAppKey.h"

namespace rdna4native {
namespace g4 {

// ---- the switch -----------------------------------------------------------------------------------------------------------------------------------------
using rdna4latch::kLatchUnset;
using rdna4latch::kLatchOff;
using rdna4latch::kLatchOn;
constexpr uint32_t latch_value(bool present, uint32_t value) { return garnetboot::on_unless_zero(present, value) ? kLatchOn : kLatchOff; }
constexpr uint32_t strict_latch_value(bool present, uint32_t value) { return (present && value == 1u) ? kLatchOn : kLatchOff; }
constexpr bool latch_is_on(uint32_t latch) { return latch == kLatchOn; }
// The APP role exists only with BOTH latches: the G2 session array is what gives an app its own VMID.
constexpr bool apps_enabled(bool appsLatchOn, bool multiLatchOn) { return appsLatchOn && multiLatchOn; }

// ---- the allow-list (accel action 104 `appallow`) & denylist (accel action 110 `appdeny`) ---------------------------------------------------------------
// kMaxEntries / kMaxDenyEntries slots of 60-bit keys (GarnetAppKey.h); 0 = an empty slot. Static arrays (zero at boot, reloaded at activation).
// Lock-free: add claims an empty slot with a compare-and-swap (lowest-slot settle), remove clears every slot holding the key, contains / list only load.
constexpr uint32_t kMaxEntries = 32u;
constexpr uint32_t kListPerPage = 9u;    // outputs o[4..12]
constexpr uint32_t kListPages = (kMaxEntries + kListPerPage - 1u) / kListPerPage;   // 4
static_assert(kListPages == 4u && kListPages * kListPerPage >= kMaxEntries, "four pages of nine hold the 32 entries");
constexpr uint32_t kMaxDenyEntries = 64u;
constexpr uint32_t kDenyListPages = (kMaxDenyEntries + kListPerPage - 1u) / kListPerPage;   // 8
static_assert(kDenyListPages == 8u && kDenyListPages * kListPerPage >= kMaxDenyEntries, "eight pages of nine hold the 64 deny entries");

inline bool list_contains(const uint64_t *l, uint32_t cap, uint64_t key) {
    if (key == 0ull) return false;
    for (uint32_t i = 0; i < cap; i++) if (__atomic_load_n(&l[i], __ATOMIC_ACQUIRE) == key) return true;
    return false;
}
inline uint32_t list_count(const uint64_t *l, uint32_t cap) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < cap; i++) if (__atomic_load_n(&l[i], __ATOMIC_ACQUIRE) != 0ull) n++;
    return n;
}
enum AllowCode : uint32_t { kAllowOk = 0u, kAllowOff = 1u, kAllowBadArg = 2u, kAllowFull = 3u, kAllowExists = 4u, kAllowNotFound = 5u };
// The two hooks (test seams, a no-op in the kernel) run where a second adder can interleave: hook(0) after the contains check and before the claim, hook(1) after the claim and before the settle.
template <class Hook>
inline uint32_t list_add_h(uint64_t *l, uint32_t cap, uint64_t key, Hook &&hook) {
    if (key == 0ull || (key & ~RDNA4A_KEY_MASK) != 0ull) return kAllowBadArg;
    if (list_contains(l, cap, key)) return kAllowExists;
    // 0.0.642: a slot is claimed with ONE compare-and-swap 0 -> key, so two adders can never write the same slot; a slot that another adder just filled with the SAME key means the key
    // is present (success). Two adders of the same key may still claim two different slots (both passed the contains check): the LOWEST slot wins, every adder settles it after its
    // claim (it retreats from its own slot when a lower slot holds the key, and clears any higher duplicate), so a duplicate never keeps a spare slot and never starves a distinct key.
    // A full scan is retried a few times: the duplicates it saw may be about to retreat.
    hook(0u);
    for (uint32_t attempt = 0; attempt < 4u; attempt++) {
        for (uint32_t i = 0; i < cap; i++) {
            uint64_t e = 0ull;
            if (!__atomic_compare_exchange_n(&l[i], &e, key, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                if (e == key) return kAllowExists;   // another adder of the same key got this slot: the key is present
                continue;
            }
            hook(1u);
            for (uint32_t j = 0; j < cap; j++) {
                if (j == i || __atomic_load_n(&l[j], __ATOMIC_ACQUIRE) != key) continue;
                if (j < i) { uint64_t k2 = key; __atomic_compare_exchange_n(&l[i], &k2, 0ull, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE); return kAllowExists; }
                uint64_t k3 = key; __atomic_compare_exchange_n(&l[j], &k3, 0ull, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            }
            return kAllowOk;
        }
        if (list_contains(l, cap, key)) return kAllowExists;
    }
    return kAllowFull;
}
inline uint32_t list_remove(uint64_t *l, uint32_t cap, uint64_t key) {
    if (key == 0ull || (key & ~RDNA4A_KEY_MASK) != 0ull) return kAllowBadArg;
    bool hit = false;
    for (uint32_t i = 0; i < cap; i++) {
        uint64_t e = key;
        if (__atomic_compare_exchange_n(&l[i], &e, 0ull, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) hit = true;
    }
    return hit ? kAllowOk : kAllowNotFound;
}
inline uint32_t list_clear(uint64_t *l, uint32_t cap) {
    for (uint32_t i = 0; i < cap; i++) (void)__atomic_exchange_n(&l[i], 0ull, __ATOMIC_ACQ_REL);
    return kAllowOk;
}
inline bool al_contains(const uint64_t *l, uint64_t key) { return list_contains(l, kMaxEntries, key); }
inline uint32_t al_count(const uint64_t *l) { return list_count(l, kMaxEntries); }
template <class Hook>
inline uint32_t al_add_h(uint64_t *l, uint64_t key, Hook &&hook) { return list_add_h(l, kMaxEntries, key, hook); }
inline uint32_t al_add(uint64_t *l, uint64_t key) { return al_add_h(l, key, [](uint32_t) {}); }
inline uint32_t al_remove(uint64_t *l, uint64_t key) { return list_remove(l, kMaxEntries, key); }
inline bool dl_contains(const uint64_t *l, uint64_t key) { return list_contains(l, kMaxDenyEntries, key); }
inline uint32_t dl_count(const uint64_t *l) { return list_count(l, kMaxDenyEntries); }
template <class Hook>
inline uint32_t dl_add_h(uint64_t *l, uint64_t key, Hook &&hook) { return list_add_h(l, kMaxDenyEntries, key, hook); }
inline uint32_t dl_add(uint64_t *l, uint64_t key) { return dl_add_h(l, key, [](uint32_t) {}); }
inline uint32_t dl_remove(uint64_t *l, uint64_t key) { return list_remove(l, kMaxDenyEntries, key); }
inline uint32_t dl_clear(uint64_t *l) { return list_clear(l, kMaxDenyEntries); }

// ---- 0.0.641: the strike table --------------------------------------------------------------------------------------------------------------------------
// Per executable name (the allow-list key): how many automatic recoveries (G2) were blamed on an APP session of that name this boot. At kStrikeLimit the name is refused at open
// (kReasonAppNotAllowed). kStrikeSlots > kMaxAutoRecoveries: the kernel never runs more than g2::kMaxAutoRecoveries recoveries per boot, so the table cannot fill; if it somehow did,
// strike_add answers kStrikeLimit (fail closed). Lock-free (CAS claim of an empty slot, atomic add), zero at every boot, never persisted.
constexpr uint32_t kStrikeSlots = 4u, kStrikeLimit = 3u;
static_assert(kStrikeSlots > g2::kMaxAutoRecoveries && kStrikeLimit == g2::kMaxAutoRecoveries, "the table holds a slot for every possible recovery; the limit is the per-boot budget");
struct StrikeTab { uint64_t key[kStrikeSlots]; uint32_t n[kStrikeSlots]; };
inline uint32_t strike_count(const StrikeTab &t, uint64_t key) {
    if (key == 0ull) return 0u;
    for (uint32_t i = 0; i < kStrikeSlots; i++) if (__atomic_load_n(&t.key[i], __ATOMIC_ACQUIRE) == key) return __atomic_load_n(&t.n[i], __ATOMIC_ACQUIRE);
    return 0u;
}
// One strike for `key`; returns the count after it.
inline uint32_t strike_add(StrikeTab &t, uint64_t key) {
    if (key == 0ull) return kStrikeLimit;
    for (uint32_t i = 0; i < kStrikeSlots; i++) {
        uint64_t e = 0ull;
        if (__atomic_load_n(&t.key[i], __ATOMIC_ACQUIRE) == key || __atomic_compare_exchange_n(&t.key[i], &e, key, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || e == key)
            return __atomic_add_fetch(&t.n[i], 1u, __ATOMIC_ACQ_REL);
    }
    return kStrikeLimit;
}
constexpr bool strike_refused(uint32_t count) { return count >= kStrikeLimit; }
// Called only with the APP role enabled. Default admission allows any non-denied, non-struck-out app;
// strictAllowList (garnet-apps-allowlist=1) also requires membership on the kernel allow-list.
constexpr bool app_admit(bool onAllowList, uint32_t strikes, bool strictAllowList = false, bool onDenyList = false) { return !onDenyList && (onAllowList || !strictAllowList) && !strike_refused(strikes); }

// ---- the verbs (104 appallow, 110 appdeny) -----------------------------------------------------------------------------------------------------------------
constexpr uint32_t kActAppAllow = 104u;
constexpr uint32_t kActAppDeny = 110u;
constexpr bool is_g4_action(uint32_t a) { return a == kActAppAllow || a == kActAppDeny; }
constexpr bool action_admitted(bool appsEnabled, uint32_t a) { return appsEnabled && is_g4_action(a); }
constexpr uint32_t arg_op(uint64_t arg) { return (uint32_t)(arg >> RDNA4A_OP_SHIFT); }
constexpr uint64_t arg_payload(uint64_t arg) { return arg & RDNA4A_KEY_MASK; }
constexpr bool args_ok(uint32_t a, uint64_t arg) {
    return a == kActAppAllow ? ((arg_op(arg) == RDNA4A_OP_ADD || arg_op(arg) == RDNA4A_OP_REMOVE) ? arg_payload(arg) != 0ull
                                                                                                 : arg_op(arg) == RDNA4A_OP_STRIKES ? arg_payload(arg) == 0ull   // 0.0.641
                                                                                                 : (arg_op(arg) == RDNA4A_OP_LIST && arg_payload(arg) < (uint64_t)kListPages))
         : a == kActAppDeny  ? ((arg_op(arg) == RDNA4A_OP_ADD || arg_op(arg) == RDNA4A_OP_REMOVE) ? arg_payload(arg) != 0ull
                                                                                                 : arg_op(arg) == RDNA4A_OP_CLEAR ? arg_payload(arg) == 0ull
                                                                                                 : (arg_op(arg) == RDNA4A_OP_LIST && arg_payload(arg) < (uint64_t)kDenyListPages))
         : false;
}
constexpr bool native_exempt(bool appsEnabled, uint32_t a, uint64_t arg) { return action_admitted(appsEnabled, a) && args_ok(a, arg); }
constexpr uint32_t kOutN = 13u;
// Shared executor for appallow (104, 32 slots) and appdeny (110, 64 slots):
// o[0] = AllowCode, o[1] = entries after, o[2] = op, o[3] = cap, o[4..12] = key / page slots / strike table.
inline uint32_t list_verb_run(uint32_t action, bool appsEnabled, uint64_t *l, uint32_t cap, uint64_t arg, uint64_t *o, const StrikeTab *st = nullptr) {
    for (uint32_t i = 0; i < kOutN; i++) o[i] = 0ull;
    o[3] = cap;
    if (!appsEnabled) { o[0] = kAllowOff; return kAllowOff; }
    if (!args_ok(action, arg)) { o[0] = kAllowBadArg; return kAllowBadArg; }
    const uint32_t op = arg_op(arg);
    const uint64_t pl = arg_payload(arg);
    uint32_t rc = kAllowOk;
    o[2] = op;
    if (op == RDNA4A_OP_ADD) { rc = list_add_h(l, cap, pl, [](uint32_t) {}); o[4] = pl; }
    else if (op == RDNA4A_OP_REMOVE) { rc = list_remove(l, cap, pl); o[4] = pl; }
    else if (op == RDNA4A_OP_CLEAR) { rc = list_clear(l, cap); }
    else if (op == RDNA4A_OP_STRIKES) {   // 0.0.641: o[4 + 2i] = the key, o[5 + 2i] = its strikes (slot order, 0 = empty slot); o[12] = the limit
        for (uint32_t i = 0; i < kStrikeSlots && st != nullptr; i++) { o[4 + 2 * i] = __atomic_load_n(&st->key[i], __ATOMIC_ACQUIRE); o[5 + 2 * i] = st->key[i] != 0ull ? __atomic_load_n(&st->n[i], __ATOMIC_ACQUIRE) : 0ull; }
        o[12] = kStrikeLimit;
    } else {
        for (uint32_t i = 0; i < kListPerPage; i++) {
            const uint32_t idx = (uint32_t)pl * kListPerPage + i;
            o[4 + i] = idx < cap ? __atomic_load_n(&l[idx], __ATOMIC_ACQUIRE) : 0ull;
        }
    }
    o[0] = rc; o[1] = list_count(l, cap);
    return rc;
}
inline uint32_t verb_run(bool appsEnabled, uint64_t *l, uint64_t arg, uint64_t *o, const StrikeTab *st = nullptr) {
    return list_verb_run(kActAppAllow, appsEnabled, l, kMaxEntries, arg, o, st);
}
inline uint32_t deny_verb_run(bool appsEnabled, uint64_t *l, uint64_t arg, uint64_t *o) {
    return list_verb_run(kActAppDeny, appsEnabled, l, kMaxDenyEntries, arg, o, nullptr);
}

// ---- the budget report (QueryInfo, ABI 1.10) ----------------------------------------------------------------------------------------------------------------
struct BudgetReport { uint32_t flags; uint64_t cap, avail; };
// OFF (not multi-session) or WindowServer's session: no budget applies, everything 0. Otherwise: the shared non-WindowServer allowance (g2::app_vram_cap),
// and what is still available to this session now = min(cap - held by all non-WindowServer sessions, free bytes of the VRAM pools). ptHeld = page-table
// bytes already taken from the visible pool; every input comes from one snapshot under gCliLock.
inline BudgetReport budget_report(bool multi, bool isWs, bool isApp, uint64_t othersHeld, uint64_t poolTotal, uint64_t poolFree, uint64_t ptHeld) {
    BudgetReport r { 0u, 0ull, 0ull };
    if (!multi || isWs) return r;
    const uint64_t cap = g2::app_vram_cap(poolTotal, poolFree, othersHeld, ptHeld);
    r.flags = (uint32_t)RDNA4N_BUDGET_VALID | (isApp ? (uint32_t)RDNA4N_BUDGET_APP : 0u);
    r.cap = cap; r.avail = g2::app_vram_avail(cap, othersHeld, poolFree);
    return r;
}
inline void budget_pack(const BudgetReport &b, uint32_t *reserved) {
    reserved[RDNA4N_INFO_R_BUDGET_FLAGS] = b.flags;
    reserved[RDNA4N_INFO_R_BUDGET_CAP_LO] = (uint32_t)(b.cap & 0xFFFFFFFFull);   reserved[RDNA4N_INFO_R_BUDGET_CAP_HI] = (uint32_t)(b.cap >> 32);
    reserved[RDNA4N_INFO_R_BUDGET_AVAIL_LO] = (uint32_t)(b.avail & 0xFFFFFFFFull); reserved[RDNA4N_INFO_R_BUDGET_AVAIL_HI] = (uint32_t)(b.avail >> 32);
}

// ---- defence in depth: what an APP session's engine calls refuse by themselves ------------------------------------------------------------------------------
enum AppCall : uint32_t { kCallReadRegs = 0u, kCallScanout = 1u, kCallOther = 2u };
constexpr bool app_call_allowed(bool isApp, uint32_t call) { return !isApp || call == (uint32_t)kCallOther; }

// ---- R6 on the CLOSE path -----------------------------------------------------------------------------------------------------------------------------------
// Called with the descriptor's retain count read BEFORE the closing session drops its own reference. A visible-VRAM BO whose descriptor has a reference beyond the BO record's
// own is still CPU-mapped by some process: with the switch ON its range must not go back to the pool (the mapping can read and write whoever is handed that range next).
// OFF: as 0.0.629 (always returned). Everything that is not visible VRAM (GTT pages belong to the descriptor, host imports to the caller, the hi pool is not CPU-mappable) returns.
// 0.0.641 (G4 review HIGH 1a): `appsOn` is apps_on() (garnet-apps AND garnet-multisession), NOT multi_on(): with garnet-apps absent the close path frees every BO exactly as 0.0.632 did.
constexpr bool close_vram_return_ok(bool appsOn, bool isVisVram, bool hasDescriptor, uint32_t descriptorRefs) {
    return !(appsOn && isVisVram && hasDescriptor && descriptorRefs > 1u);
}
// 0.0.641 (G4 review HIGH 1b): how many IOUserClient::removeMappingForDescriptor calls the close-time sweep makes for one BO. descriptorRefs = the descriptor's retain count read BEFORE the
// sweep takes its own reference: 1 (the BO record's, IODeviceMemory::withRange) + one per live IOMemoryMap made from it (each map retains its descriptor; clientMemoryForType's own +1 is
// released by XNU's mapClientMemory64 right after createMappingInTask). So refs - 1 maps exist at most, each removal returns one retained map, releasing it drops that map's reference
// (and unmaps it from the task if the task is alive). 0 = nothing to do: apps OFF, not visible VRAM, no descriptor, or no mapping. Bounded so a corrupt count cannot loop.
constexpr uint32_t kUnmapMaxPerBo = 256u;
constexpr uint32_t unmap_attempts(bool appsOn, bool isVisVram, bool hasDescriptor, uint32_t descriptorRefs) {
    return (appsOn && isVisVram && hasDescriptor && descriptorRefs > 1u) ? (descriptorRefs - 1u < kUnmapMaxPerBo ? descriptorRefs - 1u : kUnmapMaxPerBo) : 0u;
}

// ---- 0.0.641 (G4 review): the visible-VRAM pool -------------------------------------------------------------------------------------------------------------
// The visible pool (BAR0, about 200-217 MiB after the carve-outs on a small BAR) is what scanout, GPU page tables (PtMem), descriptor pools and CPU-mapped BOs need.
// On small BAR (!fullBar), ANY NO_CPU_ACCESS BO (place_decide's hiOk) — including WindowServer's — tries the hi pool first so GPU-only textures/slabs never starve visible VRAM
// or page-table allocations; with apps ON a non-WindowServer session may also hold at most kAppVis*MiB of visible VRAM TOGETHER (a cap on top of the shared allowance, which is measured against visible + hi VRAM).
constexpr uint32_t kAppVisDefaultMiB = 64u, kAppVisMinMiB = 16u, kAppVisMaxMiB = 128u;
// boot-arg rdna4-appvis=<MiB>: in range 16..128 it is the cap; absent or out of range, the default (64 MiB).
constexpr uint64_t appvis_cap_bytes(bool present, uint32_t mib) { return (uint64_t)((present && mib >= kAppVisMinMiB && mib <= kAppVisMaxMiB) ? mib : kAppVisDefaultMiB) << 20; }
// The small-BAR visible-pool sub-cap applies only when apps are ON and BAR0 is <= 1 GiB;
// on a full-BAR (> 1 GiB) boot the visible pool IS almost all usable VRAM and non-WindowServer
// sessions remain bounded by g2::app_vram_budget_ok.
constexpr bool appvis_active(bool appsOn, bool fullBar) { return appsOn && !fullBar; }
constexpr bool appvis_ok(bool appsOn, bool isWs, uint64_t held, uint64_t add, uint64_t cap) { return !appsOn || isWs || !s1c::would_exceed(held, add, cap); }
// On small BAR (!fullBar), route ALL NO_CPU_ACCESS BOs (WindowServer and non-WS alike, apps ON or OFF) to the hi pool first so visible VRAM stays free for scanout, CPU-mapped BOs, and page tables.
constexpr bool hi_first(bool fullBar, bool hiOk) { return !fullBar && hiOk; }
// Does a non-WindowServer BO count against the visible cap? Yes when it was placed in the visible pool (not hi, not GTT) with apps ON.
constexpr bool appvis_counts(bool appsOn, bool isWs, bool placedVisible) { return appsOn && !isWs && placedVisible; }

// ---- 0.0.641: the "open refused" log line --------------------------------------------------------------------------------------------------------------------
// Every Metal-enumerating process of a user session probes the RDNA4N open (the bundle's gate), so with the switches off the kernel logged one line per process. At most kLogPerSec lines
// per second; a window that dropped lines reports "N suppressed" once, at the start of the next window. One 64-bit word (second | lines used << 32 | suppressed << 48) so a CAS loop can
// advance it without a lock. A log-only rate limiter: nothing else reads it.
constexpr uint32_t kLogPerSec = 5u;
inline uint64_t log_gate_step(uint64_t w, uint64_t nowSec, bool *admit, uint32_t *suppressedBefore) {
    const uint64_t sec = w & 0xFFFFFFFFull; const uint32_t used = (uint32_t)((w >> 32) & 0xFFFFu), supp = (uint32_t)((w >> 48) & 0xFFFFu);
    *suppressedBefore = 0u;
    if ((nowSec & 0xFFFFFFFFull) != sec) { *suppressedBefore = supp; *admit = true; return (nowSec & 0xFFFFFFFFull) | (1ull << 32); }
    if (used < kLogPerSec) { *admit = true; return w + (1ull << 32); }
    *admit = false; return supp < 0xFFFFu ? w + (1ull << 48) : w;
}

} // namespace g4
} // namespace rdna4native
