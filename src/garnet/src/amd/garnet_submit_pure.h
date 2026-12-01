//
//  garnet_submit_pure.h - the PURE half of native-stack step S1c (kext 0.0.601): the arithmetic and the decisions behind the native
//  user client (driver design). No kernel header is included, so tests/native_s1c_test.cpp compiles this on the
//  host Mac and drives the exact functions the kext calls. The hardware/IOKit half is native_s1c.cpp and GarnetNativeClient.cpp.
//
//  Contents: return codes, BoCreate placement decisions, GemVa validation and the flag -> PTE table, the VA map (overlap, exact
//  match, EXEC coverage of an IB), the page-table walker/mapper over an abstract memory (host tests walk the result), the
//  Submit chunk parser (exact-size, refuse-everything-else), the ring free-space arithmetic including wrap, the HUNG latch state
//  machine, WaitSeq target resolution, the Submit packet builder (user fence BEFORE the kernel seqno) and the fence-window
//  slot picker.
//
#pragma once
#include <stdint.h>

#include "GarnetNativeABI.h"
#include "garnet_native_boot_pure.h"
#include "cp_pm4_gfx12.h"     // cp_p3, kP3_* (stdint only)
#include "amdgpu_pm4.h"       // pm4_release_mem_dw1/2 (stdint only)

namespace rdna4native {
namespace s1c {

// ---- return codes: the kIOReturn values the contract names (the kext static_asserts them against IOReturn.h) ------------------
constexpr uint32_t kOk = 0u;
constexpr uint32_t kBadArg = 0xe00002c2u, kNotFound = 0xe00002f0u, kUnsupported = 0xe00002c7u, kNoMemory = 0xe00002bdu;
constexpr uint32_t kNoResources = 0xe00002beu, kNotReady = 0xe00002d8u, kExclusive = 0xe00002c5u, kNotPrivileged = 0xe00002c1u;
constexpr uint32_t kNotPermitted = 0xe00002e2u, kTimeout = 0xe00002d6u, kAborted = 0xe00002ebu;

// ---- limits ---------------------------------------------------------------------------------------------------------------------
constexpr uint64_t kPage       = 4096ull;
constexpr uint64_t kMaxAlign   = 2ull << 20;
constexpr uint64_t kMaxBoBytes = 1ull << 40;        // overflow guard only; real limits are the pools
constexpr uint64_t kGttCapLegacy   = 512ull << 20;      // legacy / WindowServer per-client GTT cap
constexpr uint64_t kGttMaxBoLegacy = 64ull << 20;
constexpr uint64_t kGttCap         = kGttCapLegacy;
constexpr uint64_t kGttMaxBo       = kGttMaxBoLegacy;
constexpr uint64_t kGttHostReserve = 2ull << 30;        // matches rdna4native::g2::kHostSysReserve

struct GttLimits { uint64_t cap, maxBo; };
constexpr GttLimits gtt_limits(uint64_t physMemBytes, bool ws) {
    if (ws || physMemBytes == 0ull) return GttLimits{ kGttCapLegacy, kGttMaxBoLegacy };
    const uint64_t eff = physMemBytes > kGttHostReserve ? (physMemBytes - kGttHostReserve) : 0ull;
    const uint64_t q   = (eff / 4ull) & ~((2ull << 20) - 1ull);
    const uint64_t cap = q < kGttCapLegacy ? kGttCapLegacy : (q > (4ull << 30) ? (4ull << 30) : q);
    const uint64_t boQ = (cap / 2ull) & ~((2ull << 20) - 1ull);
    const uint64_t bo  = boQ < kGttMaxBoLegacy ? kGttMaxBoLegacy : (boQ > (1ull << 30) ? (1ull << 30) : boQ);
    return GttLimits{ cap, bo };
}
constexpr uint64_t kPtCap      = 32ull << 20;       // page-table bytes per client
constexpr uint32_t kMaxMaps    = 16384u;
constexpr uint64_t kVaFirst    = 0x10000ull;
constexpr uint64_t kWaitCapNs  = RDNA4N_WAIT_CAP_NS;
constexpr uint32_t kRingSlack  = 16u;
constexpr uint32_t kWbOffsetNativeSeq = 0x0C0u;     // in the CP write-back page; Rptr 0x000, Wptr 0x040, Fence 0x080 are taken
static_assert(kWbOffsetNativeSeq % 8u == 0u && kWbOffsetNativeSeq != 0x000u && kWbOffsetNativeSeq != 0x040u &&
              kWbOffsetNativeSeq != 0x080u && (kWbOffsetNativeSeq >= 0x088u), "the native seqno slot: aligned, clear of Rptr/Wptr/Fence");

// ---- generic table helpers ----------------------------------------------------------------------------------------------
// Lowest free id in [first, last] of `used` (indexed by id), or 0 when full. 0 is never a valid id.
inline uint32_t lowest_free(const uint8_t *used, uint32_t first, uint32_t last) {
    for (uint32_t i = first; i <= last; i++) if (used[i] == 0) return i;
    return 0u;
}
inline bool id_live(const uint8_t *used, uint32_t last, uint32_t id) { return id != 0u && id <= last && used[id] != 0; }
// used + add > cap without overflow.
constexpr bool would_exceed(uint64_t used, uint64_t add, uint64_t cap) { return add > cap || used > cap - add; }

// ---- BoCreate placement -----------------------------------------------------------------------------------------------------
enum PlaceKind : uint32_t { kPlaceNone = 0, kPlaceVis = 1, kPlaceGtt = 2 };
struct Place { uint32_t rc; uint32_t kind; uint64_t size; uint64_t align; bool uc; bool hiOk; bool dcc; };
// Kill-switch boot-arg `garnet-dcc=0`: default ON (all VRAM BOs are zeroed once at BoCreate).
constexpr bool dcc_boot_enabled(bool present, uint32_t val) { return !present || val != 0u; }
// VRAM zeroing strategy at BoCreate (always runs before publishing the handle):
//   - Visible non-DCC: unlocked BAR0 memset + HDP flush
//   - Hi-pool non-DCC: unlocked SDMA0 COPY_LINEAR from kernel zero VRAM buffer (fallback: clear PT DCC=0)
//   - DCC (visible ReBAR or hi-pool): dedicated kernel clear PT (PTE.DCC=1) + large CP_DMA IB + GL2 WB/INV
enum BoZeroKind : uint32_t { kBoZeroBar0 = 0u, kBoZeroSdma = 1u, kBoZeroGfxPt = 2u };
constexpr BoZeroKind bo_zero_kind(bool isVis, bool dcc) { return dcc ? kBoZeroGfxPt : (isVis ? kBoZeroBar0 : kBoZeroSdma); }
constexpr bool bo_needs_bar0_zero(bool isVis, bool dcc) { return bo_zero_kind(isVis, dcc) == kBoZeroBar0; }
// Visible-pool DCC BOs (ReBAR) flush/invalidate GL2 before recycling back to vram_alloc for non-DCC BAR0 reuse.
constexpr bool bo_needs_free_gl2_inv(bool isVis, bool dcc) { return isVis && dcc; }
// Kill-switch boot-arg `garnet-hugepage=0`: default ON when absent or nonzero.
constexpr bool hugepage_boot_enabled(bool present, uint32_t val) { return !present || val != 0u; }
// Kill-switch boot-arg `garnet-async-compute=0`: default ON when absent or nonzero.
constexpr bool async_compute_boot_enabled(bool present, uint32_t val) { return !present || val != 0u; }
constexpr bool async_compute_active(bool kcqMapped, bool kcqTestPassed, bool bootArgOn) { return kcqMapped && kcqTestPassed && bootArgOn; }
// Compute-ring seqno tag (bit 62). RDNA4N_SEQ_LAST (all-ones) always targets the GFX ring.
constexpr bool seq_is_compute(uint64_t seq) { return seq != RDNA4N_SEQ_LAST && (seq & RDNA4N_SEQ_RING_COMPUTE) != 0ull; }
constexpr bool seq_is_vcn(uint64_t seq) { return seq != RDNA4N_SEQ_LAST && (seq & RDNA4N_SEQ_RING_VCN) != 0ull; }
constexpr bool seq_tags_valid(uint64_t seq) { return seq == RDNA4N_SEQ_LAST || (!(seq >> 63) && !(seq_is_compute(seq) && seq_is_vcn(seq))); }
constexpr uint64_t seq_raw(uint64_t seq) { return seq & ~(RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN); }
constexpr uint64_t seq_with_ring(uint64_t raw, bool isCompute) { return isCompute ? (raw | RDNA4N_SEQ_RING_COMPUTE) : raw; }
constexpr uint64_t seq_with_vcn(uint64_t raw) { return raw | RDNA4N_SEQ_RING_VCN; }
constexpr uint32_t seq_ring_index(uint64_t seq) { return seq_is_vcn(seq) ? 2u : seq_is_compute(seq) ? 1u : 0u; }
// Opportunistic 2 MiB VRAM alignment ONLY when `size` is an exact multiple of 2 MiB (zero rounding waste in VRAMBumpAllocator).
constexpr uint64_t bo_alloc_align(uint64_t size, uint64_t reqAlign, bool hugeOn) {
    return (hugeOn && size >= kHuge2mBytes && (size & kHuge2mMask) == 0ull && reqAlign < kHuge2mBytes) ? kHuge2mBytes : reqAlign;
}
static_assert(bo_alloc_align(2ull << 20, 4096ull, true) == (2ull << 20), "exact 2 MiB BO tries 2 MiB align");
static_assert(bo_alloc_align(3ull << 20, 4096ull, true) == 4096ull, "non-multiple 3 MiB BO keeps reqAlign (zero waste)");
static_assert(bo_alloc_align(2ull << 20, 4096ull, false) == 4096ull, "garnet-hugepage=0 keeps reqAlign");
constexpr uint64_t kGemAccepted = RDNA4N_GEM_CPU_ACCESS_REQUIRED | RDNA4N_GEM_NO_CPU_ACCESS | RDNA4N_GEM_CPU_GTT_USWC | RDNA4N_GEM_VRAM_CLEARED |
    RDNA4N_GEM_VRAM_CONTIGUOUS | RDNA4N_GEM_VM_ALWAYS_VALID | RDNA4N_GEM_EXPLICIT_SYNC | RDNA4N_GEM_DISCARDABLE | RDNA4N_GEM_UNCACHED |
    RDNA4N_GEM_GFX12_DCC | RDNA4N_GEM_VIRTIO_SHARED;
constexpr bool pow2(uint64_t v) { return v != 0ull && (v & (v - 1ull)) == 0ull; }
// The contract's S1c policy. Malformed sizes/alignments are BadArg; a well-formed request S1c does not implement (a CPU/GDS/GWS/OA/
// DOORBELL domain, no domain, an unlisted/refused GEM flag) is Unsupported. Anything containing VRAM goes to the visible pool first.
constexpr Place place_decide(uint64_t boSize, uint64_t alignment, uint64_t domains, uint64_t flags) {
    if (boSize == 0ull || boSize > kMaxBoBytes) return Place{ kBadArg, kPlaceNone, 0, 0, false, false, false };
    if (alignment != 0ull && (!pow2(alignment) || alignment > kMaxAlign)) return Place{ kBadArg, kPlaceNone, 0, 0, false, false, false };
    const uint64_t size = (boSize + kPage - 1ull) & ~(kPage - 1ull);
    const uint64_t align = alignment < kPage ? kPage : alignment;
    if (domains == 0ull || (domains & ~(uint64_t)(RDNA4N_GEM_DOMAIN_GTT | RDNA4N_GEM_DOMAIN_VRAM)) != 0ull)
        return Place{ kUnsupported, kPlaceNone, size, align, false, false, false };
    if ((flags & ~kGemAccepted) != 0ull) return Place{ kUnsupported, kPlaceNone, size, align, false, false, false };
    const bool uc = (flags & RDNA4N_GEM_UNCACHED) != 0ull;
    const bool hiOk = (flags & RDNA4N_GEM_NO_CPU_ACCESS) != 0ull && (flags & RDNA4N_GEM_CPU_ACCESS_REQUIRED) == 0ull;
    const bool isVram = (domains & RDNA4N_GEM_DOMAIN_VRAM) != 0ull;
    // GFX12 DCC is valid only for non-CPU-accessible, non-uncached VRAM allocations.
    const bool dcc = isVram && !uc && hiOk && (flags & RDNA4N_GEM_GFX12_DCC) != 0ull;
    return Place{ kOk, isVram ? (uint32_t)kPlaceVis : (uint32_t)kPlaceGtt, size, align, uc, hiOk, dcc };
}

// ---- GemVa ------------------------------------------------------------------------------------------------------------------
struct VaReq { uint32_t rc; uint64_t stripped; };   // rc + the 48-bit stripped start
constexpr uint32_t kVmFlagsMapOk = RDNA4N_VM_DELAY_UPDATE | RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE | RDNA4N_VM_PAGE_EXECUTABLE |
                                   RDNA4N_VM_PAGE_PRT | RDNA4N_VM_MTYPE_MASK | RDNA4N_VM_PAGE_NOALLOC;
constexpr bool vm_mtype_known(uint32_t flags) { return ((flags & RDNA4N_VM_MTYPE_MASK) >> 5) <= 5u; }
// Everything that can be judged from the struct alone (the BO is looked up afterwards). The range must sit inside one half of the
// canonical space, the stripped start must be >= 0x10000, everything 4 KiB aligned, and the timeline fields zero.
// ABI 1.13: supports CLEAR, REPLACE, and PRT (handle == 0, offset_in_bo == 0); invalid combinations return kBadArg.
constexpr VaReq gemva_check(uint32_t operation, uint32_t handle, uint32_t pad, uint32_t flags, uint64_t va, uint64_t off, uint64_t size,
                            uint64_t tlPoint, uint32_t tlSyncobj, uint32_t nSyncobj, uint64_t inFence) {
    if (operation != RDNA4N_VA_OP_MAP && operation != RDNA4N_VA_OP_UNMAP && operation != RDNA4N_VA_OP_CLEAR && operation != RDNA4N_VA_OP_REPLACE)
        return VaReq{ kBadArg, 0 };
    if (pad != 0u || tlPoint != 0ull || tlSyncobj != 0u || nSyncobj != 0u || inFence != 0ull) return VaReq{ kBadArg, 0 };
    const bool prt = (flags & RDNA4N_VM_PAGE_PRT) != 0u;
    if (operation == RDNA4N_VA_OP_MAP || operation == RDNA4N_VA_OP_REPLACE) {
        if ((flags & ~kVmFlagsMapOk) != 0u || !vm_mtype_known(flags)) return VaReq{ kBadArg, 0 };
        if (prt) {
            if (handle != 0u || off != 0ull) return VaReq{ kBadArg, 0 };
        } else {
            if (handle == 0u) return VaReq{ kBadArg, 0 };
        }
    } else if (operation == RDNA4N_VA_OP_CLEAR) {
        if ((flags & ~kVmFlagsMapOk) != 0u || !vm_mtype_known(flags)) return VaReq{ kBadArg, 0 };
        if ((prt && handle != 0u) || off != 0ull) return VaReq{ kBadArg, 0 };
    } else {
        // UNMAP: non-PRT keeps ignoring R/W/X flags (legacy contract); PRT requires handle == 0 and offset == 0.
        if (prt) {
            if (handle != 0u || off != 0ull) return VaReq{ kBadArg, 0 };
        } else {
            if (handle == 0u) return VaReq{ kBadArg, 0 };
        }
    }
    if (((va | off | size) & (kPage - 1ull)) != 0ull || size == 0ull) return VaReq{ kBadArg, 0 };
    if (!va_canonical(va)) return VaReq{ kBadArg, 0 };
    const uint64_t s = va_strip(va);
    if (s < kVaFirst) return VaReq{ kBadArg, 0 };
    if (size > kVaMask48 + 1ull || s > (kVaMask48 + 1ull) - size) return VaReq{ kBadArg, 0 };
    if ((s >> 47) != ((s + size - 1ull) >> 47)) return VaReq{ kBadArg, 0 };      // never straddle the sign-extension seam
    return VaReq{ kOk, s };
}
constexpr bool range_in_bo(uint64_t off, uint64_t size, uint64_t boSize) { return off <= boSize && size <= boSize - off; }

// The leaf flags of a mapping (pte_encode adds IS_PTE):
//   - PRT (RDNA4N_VM_PAGE_PRT): AMDGPU_PTE_PRT_GFX12 (1<<56) | SNOOPED | SYSTEM (VALID cleared; pte_encode sets IS_PTE).
//   - BO: READ/WRITE/EXEC from the vm flags, MTYPE UC when the vm flags say UC or the BO was created UNCACHED
//         (upstream gmc_v12_0_get_vm_pte), every other MTYPE = NC = 0; GFX12 DCC (bit 58) for non-UC VRAM BOs
//         with boDcc; a GTT/host page adds SYSTEM|SNOOPED (never DCC).
constexpr uint64_t leaf_flags(uint32_t vmflags, bool boUncached, bool system, bool boDcc = false) {
    if ((vmflags & RDNA4N_VM_PAGE_PRT) != 0u) return kPtePrt | kPteSnooped | kPteSystem;
    const bool uc = (vmflags & RDNA4N_VM_MTYPE_MASK) == RDNA4N_VM_MTYPE_UC || boUncached;
    return kPteValid | ((vmflags & RDNA4N_VM_PAGE_READABLE) ? kPteRead : 0ull) | ((vmflags & RDNA4N_VM_PAGE_WRITEABLE) ? kPteWrite : 0ull) |
           ((vmflags & RDNA4N_VM_PAGE_EXECUTABLE) ? kPteExec : 0ull) |
           (uc ? kPteMtypeUC : 0ull) |
           ((!system && !uc && boDcc) ? kPteDcc : 0ull) |
           (system ? (kPteSystem | kPteSnooped) : 0ull);
}
// The flags the S1d recording carries: 0xe (R|W|X, MTYPE 0 -> NC), 0xa (R|X, NC), 0x8a (R|X, MTYPE 4 = UC).
static_assert(leaf_flags(0xe, false, false) == (kPteValid | kPteRead | kPteWrite | kPteExec), "0xe = R|W|X, NC");
static_assert(leaf_flags(0xa, false, false) == (kPteValid | kPteRead | kPteExec), "0xa = R|X, NC");
static_assert(leaf_flags(0x8a, false, false) == (kPteValid | kPteRead | kPteExec | kPteMtypeUC), "0x8a = R|X|UC");
static_assert(leaf_flags(0xe, false, true) == (kPteValid | kPteRead | kPteWrite | kPteExec | kPteSystem | kPteSnooped), "GTT adds SYSTEM|SNOOPED");
static_assert(leaf_flags(0xe, true, false) == (kPteValid | kPteRead | kPteWrite | kPteExec | kPteMtypeUC), "BO UNCACHED forces UC");
static_assert(leaf_flags(0xe, false, false, true) == (kPteValid | kPteRead | kPteWrite | kPteExec | kPteDcc), "VRAM non-UC DCC sets AMDGPU_PTE_DCC");
static_assert(leaf_flags(0xe, false, true, true) == (kPteValid | kPteRead | kPteWrite | kPteExec | kPteSystem | kPteSnooped), "GTT never sets DCC");
static_assert(leaf_flags(0xe, true, false, true) == (kPteValid | kPteRead | kPteWrite | kPteExec | kPteMtypeUC), "BO UNCACHED suppresses DCC");
static_assert(leaf_flags(0x8a, false, false, true) == (kPteValid | kPteRead | kPteExec | kPteMtypeUC), "VM MTYPE_UC suppresses DCC");
static_assert(pte_encode(0ull, leaf_flags(RDNA4N_VM_PAGE_PRT, false, false)) == kPtePrtLeaf, "PRT leaf = bit56 | SNOOPED | SYSTEM | IS_PTE, VALID clear");
static_assert(pte_encode(0ull, leaf_flags(RDNA4N_VM_PAGE_PRT | 0xeu, true, true, true)) == kPtePrtLeaf, "PRT overrides BO/DCC/RWX/VALID bits");

// ---- the VA map ---------------------------------------------------------------------------------------------------------------
struct VaEnt { uint64_t start; uint64_t size; uint64_t off; uint32_t handle; uint32_t flags; };   // stripped start; size 0 = free slot
// ReadRegs allowlist: the GB_ADDR_CONFIG neighbourhood only (absolute dwords 0x263e..0x2641). Anything else is BadArgument.
constexpr uint32_t kRegsAllowFirst = 0x263Eu, kRegsAllowLast = 0x2641u;
constexpr bool regs_allowed(uint64_t off, uint64_t count) {
    return count >= 1ull && count <= 16ull && off >= kRegsAllowFirst && off <= kRegsAllowLast && off + count - 1ull <= kRegsAllowLast;
}
constexpr bool va_ent_used(const VaEnt &e) { return e.size != 0ull; }
inline int va_overlap(const VaEnt *t, uint32_t n, uint64_t start, uint64_t size) {
    for (uint32_t i = 0; i < n; i++)
        if (va_ent_used(t[i]) && start < t[i].start + t[i].size && t[i].start < start + size) return (int)i;
    return -1;
}
inline int va_find_exact(const VaEnt *t, uint32_t n, uint32_t handle, uint64_t start, uint64_t size) {
    for (uint32_t i = 0; i < n; i++)
        if (va_ent_used(t[i]) && t[i].handle == handle && t[i].start == start && t[i].size == size) return (int)i;
    return -1;
}
inline int va_insert(VaEnt *t, uint32_t n, const VaEnt &e) {
    for (uint32_t i = 0; i < n; i++) if (!va_ent_used(t[i])) { t[i] = e; return (int)i; }
    return -1;
}
inline uint32_t va_remove_handle(VaEnt *t, uint32_t n, uint32_t handle) {
    uint32_t r = 0;
    for (uint32_t i = 0; i < n; i++) if (va_ent_used(t[i]) && t[i].handle == handle) { t[i] = VaEnt{ 0, 0, 0, 0, 0 }; r++; }
    return r;
}
inline uint32_t va_count_handle(const VaEnt *t, uint32_t n, uint32_t handle) {
    uint32_t r = 0;
    for (uint32_t i = 0; i < n; i++) if (va_ent_used(t[i]) && t[i].handle == handle) r++;
    return r;
}
constexpr uint32_t kIbNeedFlags = RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_EXECUTABLE;
// [start, start + bytes) (stripped) is entirely inside READ+EXEC-mapped ranges of this client. Mappings never overlap, so walking from the
// start and jumping to each covering mapping's end is exact.
inline bool va_exec_covered(const VaEnt *t, uint32_t n, uint64_t start, uint64_t bytes) {
    if (bytes == 0ull) return false;
    const uint64_t end = start + bytes;
    if (end < start) return false;
    uint64_t cur = start;
    for (uint32_t guard = 0; cur < end && guard <= n; guard++) {
        int hit = -1;
        for (uint32_t i = 0; i < n; i++)
            if (va_ent_used(t[i]) && t[i].start <= cur && cur < t[i].start + t[i].size) { hit = (int)i; break; }
        if (hit < 0 || t[hit].handle == 0u || (t[hit].flags & RDNA4N_VM_PAGE_PRT) != 0u || (t[hit].flags & kIbNeedFlags) != kIbNeedFlags) return false;   // an IB fetch needs a real READ+EXEC BO mapping (never PRT)
        cur = t[hit].start + t[hit].size;
    }
    return cur >= end;
}
inline bool va_exec_covered_hint(const VaEnt *t, uint32_t n, uint64_t start, uint32_t bytes, uint32_t *hint) {
    if (bytes == 0u) return false;
    const uint64_t end = start + (uint64_t)bytes;
    if (end < start) return false;
    if (hint != nullptr && *hint < n) {
        const VaEnt &e = t[*hint];
        if (va_ent_used(e) && e.handle != 0u && (e.flags & RDNA4N_VM_PAGE_PRT) == 0u &&
            (e.flags & kIbNeedFlags) == kIbNeedFlags && e.start <= start) {
            const uint64_t off = start - e.start;
            if (off <= e.size && (uint64_t)bytes <= e.size - off) return true;
        }
    }
    uint64_t cur = start;
    int firstHit = -1;
    for (uint32_t guard = 0; cur < end && guard <= n; guard++) {
        int hit = -1;
        for (uint32_t i = 0; i < n; i++)
            if (va_ent_used(t[i]) && t[i].start <= cur && cur < t[i].start + t[i].size) { hit = (int)i; break; }
        if (hit < 0 || t[hit].handle == 0u || (t[hit].flags & RDNA4N_VM_PAGE_PRT) != 0u ||
            (t[hit].flags & kIbNeedFlags) != kIbNeedFlags) return false;
        if (firstHit < 0) firstHit = hit;
        cur = t[hit].start + t[hit].size;
    }
    if (cur >= end) {
        if (hint != nullptr && firstHit >= 0) *hint = (uint32_t)firstHit;
        return true;
    }
    return false;
}

// ---- PRT tracking and partial-overlap interval splitting (ABI 1.13) -----------------------------------------------------------
constexpr bool va_ent_is_prt(const VaEnt &e) {
    return va_ent_used(e) && e.handle == 0u && (e.flags & RDNA4N_VM_PAGE_PRT) != 0u;
}
struct PrtStats { uint32_t maps; uint64_t pages; };
inline PrtStats va_prt_stats(const VaEnt *t, uint32_t n) {
    PrtStats st{ 0u, 0ull };
    for (uint32_t i = 0; i < n; i++) {
        if (va_ent_is_prt(t[i])) { st.maps++; st.pages += t[i].size / kPage; }
    }
    return st;
}
// Capacity & overlap analysis for CLEAR / REPLACE on [start, start + size) (stripped, validated).
// Because live entries are pairwise disjoint, at most one entry strictly contains [start, end) (middle split).
struct VaRangePlan {
    uint32_t freeSlots;
    uint32_t overlapping;
    uint32_t covered;      // completely inside [start, end) -> removed
    uint32_t splits;       // strictly contains [start, end) -> 0 or 1 (needs +1 slot)
    bool     hasPrtOverlap;
};
inline VaRangePlan va_range_plan(const VaEnt *t, uint32_t n, uint64_t start, uint64_t size) {
    VaRangePlan p{ 0u, 0u, 0u, 0u, false };
    const uint64_t end = start + size;
    for (uint32_t i = 0; i < n; i++) {
        if (!va_ent_used(t[i])) { p.freeSlots++; continue; }
        const uint64_t es = t[i].start, ee = es + t[i].size;
        if (end <= es || start >= ee) continue;
        p.overlapping++;
        if (va_ent_is_prt(t[i])) p.hasPrtOverlap = true;
        if (es >= start && ee <= end) p.covered++;
        else if (es < start && ee > end) p.splits++;
    }
    return p;
}
constexpr bool va_clear_fits(const VaRangePlan &p) { return p.freeSlots + p.covered >= p.splits; }
constexpr bool va_replace_fits(const VaRangePlan &p) { return p.freeSlots + p.covered >= p.splits + 1u; }
// Carve [start, start + size) out of `t[0..n)`: removes completely covered entries, trims head/tail overlaps,
// and splits a strictly containing entry into left [es, start) and right [end, ee). Atomic on capacity failure.
inline bool va_carve(VaEnt *t, uint32_t n, uint64_t start, uint64_t size) {
    const VaRangePlan plan = va_range_plan(t, n, start, size);
    if (!va_clear_fits(plan)) return false;
    const uint64_t end = start + size;
    VaEnt splitRight{ 0, 0, 0, 0, 0 };
    bool haveSplit = false;
    for (uint32_t i = 0; i < n; i++) {
        if (!va_ent_used(t[i])) continue;
        const uint64_t es = t[i].start, ee = es + t[i].size;
        if (end <= es || start >= ee) continue;
        if (es >= start && ee <= end) {
            t[i] = VaEnt{ 0, 0, 0, 0, 0 };
        } else if (es < start && ee > end) {
            const uint64_t rightOff = (t[i].handle != 0u) ? (t[i].off + (end - es)) : 0ull;
            splitRight = VaEnt{ end, ee - end, rightOff, t[i].handle, t[i].flags };
            haveSplit = true;
            t[i].size = start - es;
        } else if (es < start) {
            t[i].size = start - es;
        } else {
            const uint64_t trim = end - es;
            t[i].start = end;
            t[i].size = ee - end;
            if (t[i].handle != 0u) t[i].off += trim;
        }
    }
    if (haveSplit && va_insert(t, n, splitRight) < 0) return false;
    return true;
}
// Atomically carve [e.start, e.start + e.size) and insert `e`. Atomic on capacity failure.
inline bool va_replace_apply(VaEnt *t, uint32_t n, const VaEnt &e) {
    if (!va_ent_used(e)) return false;
    const VaRangePlan plan = va_range_plan(t, n, e.start, e.size);
    if (!va_replace_fits(plan)) return false;
    if (!va_carve(t, n, e.start, e.size)) return false;
    return va_insert(t, n, e) >= 0;
}
// Remove all PRT entries (handle == 0, RDNA4N_VM_PAGE_PRT) on session teardown.
inline uint32_t va_remove_prt(VaEnt *t, uint32_t n) {
    uint32_t r = 0;
    for (uint32_t i = 0; i < n; i++) if (va_ent_is_prt(t[i])) { t[i] = VaEnt{ 0, 0, 0, 0, 0 }; r++; }
    return r;
}

// ---- O(log N) sorted VA index over pairwise-disjoint live slots in `maps[0..cap)` ------------------------------------------
// `order[0..count)` stores indices into `maps[]` sorted ascending by `maps[slot].start`.
// Because live entries are pairwise disjoint, `start + size <= next.start`, so binary search
// on `end > addr` locates overlap, exact match, EXEC coverage, and range plans in O(log N).
inline uint32_t va_idx_lower_bound(const VaEnt *t, const uint16_t *order, uint32_t count, uint64_t addr) {
    uint32_t lo = 0u, hi = count;
    while (lo < hi) {
        const uint32_t mid = lo + ((hi - lo) >> 1);
        const VaEnt &e = t[order[mid]];
        if (e.start + e.size <= addr) lo = mid + 1u;
        else hi = mid;
    }
    return lo;
}
inline int va_idx_overlap(const VaEnt *t, const uint16_t *order, uint32_t count, uint64_t start, uint64_t size) {
    if (size == 0ull) return -1;
    const uint32_t pos = va_idx_lower_bound(t, order, count, start);
    if (pos < count && t[order[pos]].start < start + size) return (int)order[pos];
    return -1;
}
inline int va_idx_find_exact(const VaEnt *t, const uint16_t *order, uint32_t count, uint32_t handle, uint64_t start, uint64_t size) {
    const uint32_t pos = va_idx_lower_bound(t, order, count, start);
    if (pos < count) {
        const uint32_t slot = order[pos];
        const VaEnt &e = t[slot];
        if (e.handle == handle && e.start == start && e.size == size) return (int)slot;
    }
    return -1;
}
inline int va_idx_find_covering(const VaEnt *t, const uint16_t *order, uint32_t count, uint64_t addr) {
    const uint32_t pos = va_idx_lower_bound(t, order, count, addr);
    if (pos < count) {
        const uint32_t slot = order[pos];
        if (t[slot].start <= addr && addr < t[slot].start + t[slot].size) return (int)slot;
    }
    return -1;
}
inline bool va_idx_exec_covered_hint(const VaEnt *t, uint32_t cap, const uint16_t *order, uint32_t count,
                                     uint64_t start, uint32_t bytes, uint32_t *hint) {
    if (bytes == 0u) return false;
    const uint64_t end = start + (uint64_t)bytes;
    if (end < start) return false;
    if (hint != nullptr && *hint < cap) {
        const VaEnt &e = t[*hint];
        if (va_ent_used(e) && e.handle != 0u && (e.flags & RDNA4N_VM_PAGE_PRT) == 0u &&
            (e.flags & kIbNeedFlags) == kIbNeedFlags && e.start <= start) {
            const uint64_t off = start - e.start;
            if (off <= e.size && (uint64_t)bytes <= e.size - off) return true;
        }
    }
    uint32_t pos = va_idx_lower_bound(t, order, count, start);
    uint64_t cur = start;
    int firstHit = -1;
    while (cur < end && pos < count) {
        const uint32_t slot = order[pos];
        const VaEnt &e = t[slot];
        if (e.start > cur || cur >= e.start + e.size) return false;
        if (e.handle == 0u || (e.flags & RDNA4N_VM_PAGE_PRT) != 0u || (e.flags & kIbNeedFlags) != kIbNeedFlags) return false;
        if (firstHit < 0) firstHit = (int)slot;
        cur = e.start + e.size;
        pos++;
    }
    if (cur >= end) {
        if (hint != nullptr && firstHit >= 0) *hint = (uint32_t)firstHit;
        return true;
    }
    return false;
}
inline uint32_t va_idx_alloc_slot(const VaEnt *t, uint32_t cap, uint32_t &freeHint) {
    if (cap == 0u) return 0xFFFFFFFFu;
    const uint32_t start = freeHint < cap ? freeHint : 0u;
    for (uint32_t i = start; i < cap; i++) {
        if (!va_ent_used(t[i])) { freeHint = (i + 1u < cap) ? (i + 1u) : 0u; return i; }
    }
    for (uint32_t i = 0u; i < start; i++) {
        if (!va_ent_used(t[i])) { freeHint = (i + 1u < cap) ? (i + 1u) : 0u; return i; }
    }
    return 0xFFFFFFFFu;
}
inline void va_idx_insert_at(VaEnt *t, uint16_t *order, uint32_t &count, uint32_t &highWater, uint32_t slot, const VaEnt &e) {
    t[slot] = e;
    const uint32_t pos = va_idx_lower_bound(t, order, count, e.start);
    for (uint32_t i = count; i > pos; i--) order[i] = order[i - 1u];
    order[pos] = (uint16_t)slot;
    count++;
    if (slot + 1u > highWater) highWater = slot + 1u;
}
inline void va_idx_erase_slot(VaEnt *t, uint16_t *order, uint32_t &count, uint32_t &freeHint, uint32_t &highWater, uint32_t slot) {
    if (!va_ent_used(t[slot])) return;
    const uint32_t pos = va_idx_lower_bound(t, order, count, t[slot].start);
    if (pos < count && order[pos] == (uint16_t)slot) {
        for (uint32_t i = pos; i + 1u < count; i++) order[i] = order[i + 1u];
        count--;
    }
    t[slot] = VaEnt{ 0, 0, 0, 0, 0 };
    if (slot < freeHint) freeHint = slot;
    while (highWater > 0u && !va_ent_used(t[highWater - 1u])) highWater--;
}
inline VaRangePlan va_idx_range_plan(const VaEnt *t, uint32_t cap, const uint16_t *order, uint32_t count,
                                     uint64_t start, uint64_t size) {
    VaRangePlan p{ cap >= count ? (cap - count) : 0u, 0u, 0u, 0u, false };
    const uint64_t end = start + size;
    for (uint32_t pos = va_idx_lower_bound(t, order, count, start); pos < count; pos++) {
        const VaEnt &e = t[order[pos]];
        const uint64_t es = e.start, ee = es + e.size;
        if (es >= end) break;
        if (ee <= start) continue;
        p.overlapping++;
        if (va_ent_is_prt(e)) p.hasPrtOverlap = true;
        if (es >= start && ee <= end) p.covered++;
        else if (es < start && ee > end) p.splits++;
    }
    return p;
}
template <class OnDelta>
inline bool va_idx_carve(VaEnt *t, uint32_t cap, uint16_t *order, uint32_t &count, uint32_t &freeHint, uint32_t &highWater,
                         uint64_t start, uint64_t size, OnDelta &&onDelta) {
    const VaRangePlan plan = va_idx_range_plan(t, cap, order, count, start, size);
    if (!va_clear_fits(plan)) return false;
    const uint64_t end = start + size;
    VaEnt splitRight{ 0, 0, 0, 0, 0 };
    bool haveSplit = false;
    const uint32_t first = va_idx_lower_bound(t, order, count, start);
    uint32_t rd = first, wr = first;
    while (rd < count) {
        const uint32_t slot = order[rd];
        VaEnt &e = t[slot];
        const uint64_t es = e.start, ee = es + e.size;
        if (es >= end) break;
        rd++;
        if (ee <= start) { order[wr++] = (uint16_t)slot; continue; }
        if (es >= start && ee <= end) {
            if (e.handle != 0u) onDelta(e.handle, -1);
            e = VaEnt{ 0, 0, 0, 0, 0 };
            if (slot < freeHint) freeHint = slot;
        } else if (es < start && ee > end) {
            const uint64_t rightOff = (e.handle != 0u) ? (e.off + (end - es)) : 0ull;
            splitRight = VaEnt{ end, ee - end, rightOff, e.handle, e.flags };
            haveSplit = true;
            e.size = start - es;
            order[wr++] = (uint16_t)slot;
        } else if (es < start) {
            e.size = start - es;
            order[wr++] = (uint16_t)slot;
        } else {
            const uint64_t trim = end - es;
            e.start = end;
            e.size = ee - end;
            if (e.handle != 0u) e.off += trim;
            order[wr++] = (uint16_t)slot;
        }
    }
    if (wr < rd) {
        while (rd < count) order[wr++] = order[rd++];
        count = wr;
    }
    while (highWater > 0u && !va_ent_used(t[highWater - 1u])) highWater--;
    if (haveSplit) {
        const uint32_t newSlot = va_idx_alloc_slot(t, cap, freeHint);
        if (newSlot == 0xFFFFFFFFu) return false;
        va_idx_insert_at(t, order, count, highWater, newSlot, splitRight);
        if (splitRight.handle != 0u) onDelta(splitRight.handle, +1);
    }
    return true;
}
template <class OnDelta>
inline bool va_idx_replace_apply(VaEnt *t, uint32_t cap, uint16_t *order, uint32_t &count, uint32_t &freeHint, uint32_t &highWater,
                                 const VaEnt &e, OnDelta &&onDelta) {
    if (!va_ent_used(e)) return false;
    const VaRangePlan plan = va_idx_range_plan(t, cap, order, count, e.start, e.size);
    if (!va_replace_fits(plan)) return false;
    if (!va_idx_carve(t, cap, order, count, freeHint, highWater, e.start, e.size, onDelta)) return false;
    const uint32_t slot = va_idx_alloc_slot(t, cap, freeHint);
    if (slot == 0xFFFFFFFFu) return false;
    va_idx_insert_at(t, order, count, highWater, slot, e);
    if (e.handle != 0u) onDelta(e.handle, +1);
    return true;
}
inline uint32_t va_idx_remove_handle(VaEnt *t, uint16_t *order, uint32_t &count, uint32_t &freeHint, uint32_t &highWater, uint32_t handle) {
    uint32_t wr = 0u, removed = 0u;
    for (uint32_t rd = 0u; rd < count; rd++) {
        const uint32_t slot = order[rd];
        if (t[slot].handle == handle) {
            t[slot] = VaEnt{ 0, 0, 0, 0, 0 };
            if (slot < freeHint) freeHint = slot;
            removed++;
        } else {
            order[wr++] = (uint16_t)slot;
        }
    }
    count = wr;
    if (removed != 0u) while (highWater > 0u && !va_ent_used(t[highWater - 1u])) highWater--;
    return removed;
}
inline uint32_t va_idx_remove_prt(VaEnt *t, uint16_t *order, uint32_t &count, uint32_t &freeHint, uint32_t &highWater) {
    uint32_t wr = 0u, removed = 0u;
    for (uint32_t rd = 0u; rd < count; rd++) {
        const uint32_t slot = order[rd];
        if (va_ent_is_prt(t[slot])) {
            t[slot] = VaEnt{ 0, 0, 0, 0, 0 };
            if (slot < freeHint) freeHint = slot;
            removed++;
        } else {
            order[wr++] = (uint16_t)slot;
        }
    }
    count = wr;
    if (removed != 0u) while (highWater > 0u && !va_ent_used(t[highWater - 1u])) highWater--;
    return removed;
}
inline PrtStats va_idx_prt_stats(const VaEnt *t, const uint16_t *order, uint32_t count) {
    PrtStats st{ 0u, 0ull };
    for (uint32_t i = 0u; i < count; i++) {
        const VaEnt &e = t[order[i]];
        if (va_ent_is_prt(e)) { st.maps++; st.pages += e.size / kPage; }
    }
    return st;
}

// ---- the page-table tree over an abstract memory ------------------------------------------------------------------------------
// `M` supplies: uint64_t rd(uint64_t tablePa, uint32_t idx); void wr(uint64_t tablePa, uint32_t idx, uint64_t v);
//               uint64_t alloc_page()  -> the pa of a fresh ZEROED 4 KiB table page, or 0 when the page-table cap is reached.
// 2-slot stack undo for partial-overlap 2 MiB huge-leaf splits (any contiguous range touches at most 2 partial 2 MiB slots: head & tail).
struct SplitRec { uint64_t pdb0Pa; uint32_t idx; uint64_t origLeaf; };
struct SplitUndo {
    uint32_t count = 0u;
    SplitRec rec[2] = {};
    void push(uint64_t pdb0Pa, uint32_t idx, uint64_t origLeaf) {
        if (count < 2u) rec[count++] = SplitRec{ pdb0Pa, idx, origLeaf };
    }
    template <class M>
    void restore(M &m) const {
        for (uint32_t i = count; i > 0u; i--)
            m.wr(rec[i - 1u].pdb0Pa, rec[i - 1u].idx, rec[i - 1u].origLeaf);
    }
};
// Ensures the PDB1 / PDB0 chain for `va` exists under `rootPa` and returns PDB0's pa (0 on exhaustion or an unencodable pa).
template <class M>
inline uint64_t pt_ensure_pdb0(uint64_t rootPa, uint64_t va, M &m) {
    uint64_t tbl = rootPa;
    const uint32_t idx[2] = { idx_pdb2(va), idx_pdb1(va) };
    for (uint32_t lvl = 0; lvl < 2; lvl++) {
        uint64_t e = m.rd(tbl, idx[lvl]);
        if (!entry_valid(e)) {
            const uint64_t pa = m.alloc_page();
            const uint64_t enc = pa ? pde_encode(pa) : 0ull;
            if (enc == 0ull) return 0ull;
            m.wr(tbl, idx[lvl], enc);
            e = enc;
        }
        tbl = entry_pa(e);
    }
    return tbl;
}
// Split a 2 MiB PDB0 huge leaf at `(pdb0, idx0)` into 512 4 KiB PTEs (FRAG stripped) in a fresh PTB.
// Returns the new PTB PA, or 0 on allocation failure (leaving `pdb0[idx0]` untouched).
template <class M>
inline uint64_t pt_split_huge(uint64_t pdb0, uint32_t idx0, uint64_t hugeLeaf, M &m) {
    const uint64_t ptb = m.alloc_page();
    const uint64_t enc = ptb ? pde_encode(ptb) : 0ull;
    if (enc == 0ull) return 0ull;
    const uint64_t basePa = entry_pa(hugeLeaf);
    const uint64_t childFlags = huge2m_child_flags(hugeLeaf);
    for (uint32_t k = 0; k < 512u; k++)
        m.wr(ptb, k, pte_encode(basePa + (uint64_t)k * kPage, childFlags));
    m.wr(pdb0, idx0, enc);
    return ptb;
}
// Ensures the PDB1 / PDB0 / PTB chain for `va` exists under `rootPa` and returns the PTB's pa (0 on exhaustion or an unencodable pa).
// Automatically splits an existing 2 MiB PDB0 huge leaf into a 4 KiB PTB when 4 KiB granularity is needed.
template <class M>
inline uint64_t pt_ensure_ptb(uint64_t rootPa, uint64_t va, M &m) {
    const uint64_t pdb0 = pt_ensure_pdb0(rootPa, va, m);
    if (pdb0 == 0ull) return 0ull;
    const uint32_t idx0 = idx_pdb0(va);
    const uint64_t e = m.rd(pdb0, idx0);
    if (!entry_valid(e)) {
        const uint64_t pa = m.alloc_page();
        const uint64_t enc = pa ? pde_encode(pa) : 0ull;
        if (enc == 0ull) return 0ull;
        m.wr(pdb0, idx0, enc);
        return pa;
    }
    if (entry_is_huge2m(e)) return pt_split_huge(pdb0, idx0, e, m);
    return entry_pa(e);
}
// Map `pages` 4 KiB pages at `va` to consecutive physical pages starting at `firstPa`. Two passes: every table page first (the only
// step that can fail), then the leaves, so a failed call leaves no partial mapping. Returns kOk / kNoMemory / kBadArg.
// Pre-validates every leaf PTE before allocating any table page, so a BadArg leaves no leaf behind.
// When `allowHuge` is true, 2 MiB-aligned VA/PA spans of >= 512 pages write 2 MiB PDB0 huge leaves directly whenever the target PDB0
// slot is empty or already a 2 MiB huge leaf (existing 4 KiB PTBs are reused in place to avoid leaking table pages).
template <class M>
inline uint32_t pt_map(uint64_t rootPa, uint64_t va, uint64_t pages, uint64_t firstPa, uint64_t leafFlags, M &m, bool allowHuge = false) {
    if (pages == 0ull) return kBadArg;
    // Full PTE pre-check before any table allocation: overflow-safe, every PA encodable and aligned.
    // Callers guarantee `va` via gemva_check (canonical, seam, 4 KiB aligned); this checks the PA side only.
    for (uint64_t p = 0; p < pages; p++) {
        if (p * kPage / kPage != p) return kBadArg;
        const uint64_t pa = firstPa + p * kPage;
        if (pa < firstPa) return kBadArg;
        if ((pa & (kPage - 1ull)) != 0ull) return kBadArg;
        if (pte_encode(pa, leafFlags) == 0ull) return kBadArg;
    }
    for (uint64_t p = 0; p < pages;) {
        const uint64_t v = va + p * kPage;
        const uint64_t pa = firstPa + p * kPage;
        const uint64_t rem = pages - p;
        const bool canHuge = allowHuge && (leafFlags & kPteValid) != 0ull &&
                             idx_ptb(v) == 0u && rem >= kHuge2mPages && (pa & kHuge2mMask) == 0ull;
        const uint64_t pdb0 = pt_ensure_pdb0(rootPa, v, m);
        if (pdb0 == 0ull) return kNoMemory;
        const uint64_t e0 = m.rd(pdb0, idx_pdb0(v));
        if (canHuge && (!entry_valid(e0) || entry_is_huge2m(e0))) {
            p += kHuge2mPages;
            continue;
        }
        if (pt_ensure_ptb(rootPa, v, m) == 0ull) return kNoMemory;
        const uint64_t step = 512ull - idx_ptb(v);
        p += step < rem ? step : rem;                             // to the next PTB
    }
    for (uint64_t p = 0; p < pages;) {
        const uint64_t v = va + p * kPage;
        const uint64_t pa = firstPa + p * kPage;
        const uint64_t rem = pages - p;
        const bool canHuge = allowHuge && (leafFlags & kPteValid) != 0ull &&
                             idx_ptb(v) == 0u && rem >= kHuge2mPages && (pa & kHuge2mMask) == 0ull;
        const uint64_t pdb0 = pt_ensure_pdb0(rootPa, v, m);       // all present now: no allocation
        if (pdb0 == 0ull) return kNoMemory;
        const uint32_t idx0 = idx_pdb0(v);
        const uint64_t e0 = m.rd(pdb0, idx0);
        if (canHuge && (!entry_valid(e0) || entry_is_huge2m(e0))) {
            m.wr(pdb0, idx0, pte_encode_huge2m(pa, leafFlags));
            p += kHuge2mPages;
            continue;
        }
        const uint64_t ptb = pt_ensure_ptb(rootPa, v, m);         // all present now: no allocation
        if (ptb == 0ull) return kNoMemory;
        const uint64_t run = 512ull - idx_ptb(v) < rem ? 512ull - idx_ptb(v) : rem;
        for (uint64_t k = 0; k < run; k++) m.wr(ptb, idx_ptb(v) + (uint32_t)k, pte_encode(pa + k * kPage, leafFlags));
        p += run;
    }
    return kOk;
}
// Fill `pages` 4 KiB leaves at `va` with a constant leaf PTE (e.g. GFX12 PRT kPtePrtLeaf, PA == 0).
// Two passes: ensure every PTB first (so kNoMemory writes zero leaves), then overwrite leaves in place.
template <class M>
inline uint32_t pt_fill(uint64_t rootPa, uint64_t va, uint64_t pages, uint64_t leafPte, M &m) {
    if (pages == 0ull) return kBadArg;
    for (uint64_t p = 0; p < pages;) {
        const uint64_t v = va + p * kPage;
        if (pt_ensure_ptb(rootPa, v, m) == 0ull) return kNoMemory;
        p += 512ull - idx_ptb(v);
    }
    for (uint64_t p = 0; p < pages;) {
        const uint64_t v = va + p * kPage;
        const uint64_t ptb = pt_ensure_ptb(rootPa, v, m);
        if (ptb == 0ull) return kNoMemory;
        const uint64_t run = 512ull - idx_ptb(v) < pages - p ? 512ull - idx_ptb(v) : pages - p;
        for (uint64_t k = 0; k < run; k++) m.wr(ptb, idx_ptb(v) + (uint32_t)k, leafPte);
        p += run;
    }
    return kOk;
}
// Clear `pages` leaves at `va` (a missing table is skipped; full 2 MiB huge leaves are cleared directly in PDB0 with 0 allocations).
template <class M>
inline void pt_unmap(uint64_t rootPa, uint64_t va, uint64_t pages, M &m) {
    for (uint64_t p = 0; p < pages;) {
        const uint64_t v = va + p * kPage;
        const uint64_t rem = pages - p;
        const uint64_t run = 512ull - idx_ptb(v) < rem ? 512ull - idx_ptb(v) : rem;
        uint64_t tbl = rootPa; bool ok = true;
        const uint32_t idx[2] = { idx_pdb2(v), idx_pdb1(v) };
        for (uint32_t lvl = 0; lvl < 2 && ok; lvl++) {
            const uint64_t e = m.rd(tbl, idx[lvl]);
            if (!entry_valid(e) || entry_is_leaf(e)) ok = false; else tbl = entry_pa(e);
        }
        if (ok) {
            const uint32_t idx0 = idx_pdb0(v);
            const uint64_t e0 = m.rd(tbl, idx0);
            if (entry_is_huge2m(e0)) {
                if (idx_ptb(v) == 0u && run == kHuge2mPages) m.wr(tbl, idx0, 0ull);
            } else if (entry_valid(e0)) {
                const uint64_t ptb = entry_pa(e0);
                for (uint64_t k = 0; k < run; k++) m.wr(ptb, idx_ptb(v) + (uint32_t)k, 0ull);
            }
        }
        p += run;
    }
}
// Transactional unmap / clear supporting partial 2 MiB huge-leaf splits.
// Pass 1 splits at most 2 partial-overlap 2 MiB huge leaves (head & tail), recording origLeaf in SplitUndo;
// on kNoMemory, restores origLeaf and calls m.rollback() so pre-existing 2 MiB mappings remain intact.
template <class M>
inline uint32_t pt_unmap_tx(uint64_t rootPa, uint64_t va, uint64_t pages, M &m) {
    if (pages == 0ull) return kOk;
    auto snap = m.snapshot();
    SplitUndo undo {};
    for (uint64_t p = 0; p < pages;) {
        const uint64_t v = va + p * kPage;
        const uint64_t rem = pages - p;
        const uint64_t run = 512ull - idx_ptb(v) < rem ? 512ull - idx_ptb(v) : rem;
        uint64_t tbl = rootPa; bool havePdb0 = true;
        const uint32_t idx[2] = { idx_pdb2(v), idx_pdb1(v) };
        for (uint32_t lvl = 0; lvl < 2 && havePdb0; lvl++) {
            const uint64_t e = m.rd(tbl, idx[lvl]);
            if (!entry_valid(e) || entry_is_leaf(e)) havePdb0 = false; else tbl = entry_pa(e);
        }
        if (havePdb0) {
            const uint32_t idx0 = idx_pdb0(v);
            const uint64_t e0 = m.rd(tbl, idx0);
            if (entry_is_huge2m(e0) && !(idx_ptb(v) == 0u && run == kHuge2mPages)) {
                if (pt_split_huge(tbl, idx0, e0, m) == 0ull) {
                    undo.restore(m);
                    m.rollback(snap, rootPa, va, pages);
                    return kNoMemory;
                }
                undo.push(tbl, idx0, e0);
            }
        }
        p += run;
    }
    pt_unmap(rootPa, va, pages, m);
    return kOk;
}
// Host-test walker: the physical address and leaf flags `va` resolves to under `rootPa` (0 when a level is invalid).
template <class M>
inline uint64_t pt_walk(uint64_t rootPa, uint64_t va, M &m, uint64_t *leafOut) {
    uint64_t tbl = rootPa;
    const uint32_t idx[3] = { idx_pdb2(va), idx_pdb1(va), idx_pdb0(va) };
    for (uint32_t lvl = 0; lvl < 3; lvl++) {
        const uint64_t e = m.rd(tbl, idx[lvl]);
        if (!entry_valid(e)) return 0ull;
        if (entry_is_leaf(e)) {
            if (lvl != 2u) return 0ull;   // only PDB0 supports 2 MiB huge leaves
            if (leafOut) *leafOut = e;
            return entry_pa(e) | (va & kHuge2mMask);
        }
        tbl = entry_pa(e);
    }
    const uint64_t leaf = m.rd(tbl, idx_ptb(va));
    if (leafOut) *leafOut = leaf;
    return entry_valid(leaf) ? (entry_pa(leaf) | (va & (kPage - 1ull))) : 0ull;
}

// ---- large-PT quotas and transactions (3.1) ---------------------------------------------------------------------------
// Per-client cap stays kPtCap (32 MiB, 8192 table pages). 8 GiB needs ~4096 leaf tables plus a
// handful of directories (~16 MiB), so it fits one client. The global reserve array keeps its
// max indices (kArenaReserve) but the physical cap below enforces the limit.
// Global cap = min(kernelReserve, visiblePool / 4); kernelReserve is g2::kAppKernelReserve
// (64 MiB) passed in to avoid a circular include. At most 1/4 of the visible pool ever holds
// page tables, the rest stays for apps / WindowServer / scanout. Bounded by true visible free
// as well: this stops a global 256 MiB PT from eating the ~217 MiB visible aperture, it does
// not promise the allocator cannot OOM elsewhere.
constexpr uint64_t kPtGlobalCapMax = 64ull << 20;
constexpr uint64_t pt_global_cap(uint64_t visiblePoolBytes, uint64_t kernelReserveBytes) {
    const uint64_t byFrac = visiblePoolBytes / 4ull;
    uint64_t cap = kernelReserveBytes < byFrac ? kernelReserveBytes : byFrac;
    return cap > kPtGlobalCapMax ? kPtGlobalCapMax : cap;
}
constexpr bool pt_client_ok(uint64_t clientHeldBytes, uint64_t needBytes) { return !would_exceed(clientHeldBytes, needBytes, kPtCap); }
constexpr bool pt_global_ok(uint64_t globalHeldBytes, uint64_t needBytes, uint64_t visiblePoolBytes, uint64_t visibleFreeBytes,
                             uint64_t kernelReserveBytes) {
    if (needBytes > visibleFreeBytes) return false;
    return !would_exceed(globalHeldBytes, needBytes, pt_global_cap(visiblePoolBytes, kernelReserveBytes));
}
// Upper-bound table accounting for one contiguous range: leaf tables plus a few directories.
// Diagnostic upper bound only: exact new demand depends on reuse of existing tables, so a MAP
// gate must not refuse on this bound alone (it would falsely refuse reuse). The precise gate
// lives in the allocator (alloc_page): free-list reuse needs no new visible bytes and bypasses
// the global/visible checks; only a new reserve block consumes global cap and visible free.
constexpr uint64_t pt_leaf_tables(uint64_t pages) { return (pages + 511ull) / 512ull; }
constexpr uint64_t pt_bytes_upper(uint64_t pages) { return (pt_leaf_tables(pages) + 16ull) * kPage; }
// VA range pre-check for a PT transaction (caller already passed gemva_check for the MAP call;
// this re-states the PT-relevant part so the tables are never touched on a bad range).
constexpr uint32_t pt_va_precheck(uint64_t va, uint64_t pages) {
    if (pages == 0ull || (va & (kPage - 1ull)) != 0ull) return kBadArg;
    if (pages > (0xFFFFFFFFFFFFFFFFull - va) / kPage + 1ull) return kBadArg;
    const uint64_t last = va + (pages - 1ull) * kPage;
    if (!va_canonical(va) || !va_canonical(last)) return kBadArg;
    if ((va_strip(va) >> 47) != (va_strip(last) >> 47)) return kBadArg;
    if (va_strip(va) < kVaFirst) return kBadArg;
    return kOk;
}
// Transaction wrapper reusing the walker above (no second walker to drift). `M` supplies
// rd / wr / alloc_page plus snapshot / rollback with the attempted range:
//   auto snap = m.snapshot(); ... m.rollback(snap, rootPa, va, pages);
// Kernel PtMem implements snapshot as (nblk, pagesInBlk, ptPages) under gCliLock
// and rollback by walking only the attempted range and clearing directory entries that point
// into table pages allocated after snap, then returning those new block indices to the pt
// reserve (never to vram_alloc). Global held (gPtN * 16 KiB) keeps free reserve blocks, so it
// is never double-counted; free-list reuse needs no new visible bytes and bypasses the
// global/visible gate, while a new reserve block consumes global cap and visible free.
// On failure the leaves written into reused tables are cleared first (pt_unmap over the
// attempted range, safe because the caller held no overlap there). Pre-existing mappings
// outside the range are never cleared; gCliLock serialises concurrent MAPs.
// Leaf validation lives only in pt_map below (overflow/align/encodable pre-check before any
// alloc); the wrapper adds only the VA range pre-check so bad ranges never touch tables.
template <class M>
inline uint32_t pt_map_tx(uint64_t rootPa, uint64_t va, uint64_t pages, uint64_t firstPa, uint64_t leafFlags, M &m, bool allowHuge = false) {
    uint32_t rc = pt_va_precheck(va, pages);
    if (rc != kOk) return rc;
    auto snap = m.snapshot();
    rc = pt_map(rootPa, va, pages, firstPa, leafFlags, m, allowHuge);
    if (rc != kOk) {
        pt_unmap(rootPa, va, pages, m);
        m.rollback(snap, rootPa, va, pages);
    }
    return rc;
}
// Transactional constant-leaf fill (PRT MAP and PRT REPLACE) and contiguous BO REPLACE:
// Pass 1 allocates all missing PTBs before Pass 2 writes any leaf, so a failure never overwrites
// pre-existing overlapping leaves; rollback detaches newly allocated tables only (and restores any
// split 2 MiB huge leaves via child PTE[0]).
template <class M>
inline uint32_t pt_fill_tx(uint64_t rootPa, uint64_t va, uint64_t pages, uint64_t leafPte, M &m) {
    uint32_t rc = pt_va_precheck(va, pages);
    if (rc != kOk) return rc;
    auto snap = m.snapshot();
    rc = pt_fill(rootPa, va, pages, leafPte, m);
    if (rc != kOk) m.rollback(snap, rootPa, va, pages);
    return rc;
}
template <class M>
inline uint32_t pt_replace_tx(uint64_t rootPa, uint64_t va, uint64_t pages, uint64_t firstPa, uint64_t leafFlags, M &m, bool allowHuge = false) {
    uint32_t rc = pt_va_precheck(va, pages);
    if (rc != kOk) return rc;
    auto snap = m.snapshot();
    rc = pt_map(rootPa, va, pages, firstPa, leafFlags, m, allowHuge);
    if (rc != kOk) m.rollback(snap, rootPa, va, pages);
    return rc;
}

// ---- Submit: parse and validate the chunk (everything that needs no table lookups) ---------------------------------------------
constexpr uint32_t kCsHdr = 32u, kCsIb = 32u;
constexpr uint32_t kIbUnsupportedFlags = RDNA4N_IB_FLAG_CE | RDNA4N_IB_FLAG_RESET_GDS_MAX_WAVE_ID | RDNA4N_IB_FLAG_SECURE | RDNA4N_IB_FLAG_EMIT_MEM_SYNC;
constexpr uint32_t kIbKnownFlags = kIbUnsupportedFlags | RDNA4N_IB_FLAG_PREAMBLE | RDNA4N_IB_FLAG_PREEMPT | RDNA4N_IB_FLAG_TC_WB_NOT_INVALIDATE;
constexpr uint32_t kIbMaxDw = 0xFFFFFu;
inline uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
inline uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
struct CsView { uint32_t ctx, nIbs, flags, fenceHandle, fenceOffset; uint32_t badIb; uint32_t ipType; };
// Validates the header and every IB record: `size` must be exactly 32 + 32*num_ibs (checked against num_ibs read from the bytes, so a
// short buffer can never be over-read). Returns kOk / kBadArg / kUnsupported; nothing here touches the ring.
inline uint32_t cs_parse(const uint8_t *p, uint32_t size, CsView *v, bool allowCompute = false, bool allowVcn = false) {
    v->badIb = 0xFFFFFFFFu;
    v->ipType = RDNA4N_HW_IP_GFX;
    if (p == nullptr || size < kCsHdr) return kBadArg;
    if (rd32(p + 0) != RDNA4N_ABI_VERSION) return kBadArg;
    v->ctx = rd32(p + 4); v->nIbs = rd32(p + 8); v->flags = rd32(p + 12);
    v->fenceHandle = rd32(p + 16); v->fenceOffset = rd32(p + 20);
    if (v->nIbs < 1u || v->nIbs > RDNA4N_MAX_IBS) return kBadArg;
    if (size != kCsHdr + kCsIb * v->nIbs) return kBadArg;
    if (rd64(p + 24) != 0ull) return kBadArg;
    if ((v->flags & ~(uint32_t)RDNA4N_CS_HAS_FENCE) != 0u) return kBadArg;
    if ((v->flags & RDNA4N_CS_HAS_FENCE) != 0u && (v->fenceOffset & 7u) != 0u) return kBadArg;
    for (uint32_t i = 0; i < v->nIbs; i++) {
        const uint8_t *r = p + kCsHdr + kCsIb * i;
        const uint32_t pad = rd32(r + 0), fl = rd32(r + 4), bytes = rd32(r + 16), ipType = rd32(r + 20), ipInst = rd32(r + 24), ring = rd32(r + 28);
        const uint64_t va = rd64(r + 8);
        v->badIb = i;
        const bool ipOk = (ipType == RDNA4N_HW_IP_GFX) || (allowCompute && ipType == RDNA4N_HW_IP_COMPUTE) ||
                          (allowVcn && ipType == RDNA4N_HW_IP_VCN_UNIFIED);
        if (pad != 0u || !ipOk || ipInst != 0u || ring != 0u) return kBadArg;
        if (i == 0u) v->ipType = ipType;
        else if (ipType != v->ipType) return kBadArg;
        if ((fl & ~kIbKnownFlags) != 0u) return kBadArg;
        if ((fl & kIbUnsupportedFlags) != 0u) return kUnsupported;
        if (ipType == RDNA4N_HW_IP_VCN_UNIFIED && fl != 0u) return kUnsupported;
        if (bytes == 0u || (bytes & 3u) != 0u || bytes > kIbMaxDw * 4u) return kBadArg;
        if (!va_canonical(va) || (va & 3ull) != 0ull) return kBadArg;
    }
    v->badIb = 0xFFFFFFFFu;
    return kOk;
}
inline void cs_ib(const uint8_t *p, uint32_t i, uint64_t *va, uint32_t *bytes) {
    const uint8_t *r = p + kCsHdr + kCsIb * i;
    *va = rd64(r + 8); *bytes = rd32(r + 16);
}
constexpr bool cs_fence_in_bo(uint32_t off, uint64_t boSize) { return (off & 7u) == 0u && boSize >= 8ull && off <= boSize - 8ull; }

// ---- ring arithmetic ----------------------------------------------------------------------------------------------------------
constexpr uint32_t ring_free(uint32_t rptr, uint32_t wptr, uint32_t mask) { return (rptr - wptr - 1u) & mask; }
// free >= need + 16 (the contract's slack), overflow-safe.
// The native 64-bit write counter: monotonically increasing; `& mask` is only the ring index and the space check.
constexpr uint32_t ring_idx(uint64_t wc, uint32_t mask) { return (uint32_t)(wc & mask); }
constexpr uint32_t ring_free64(uint32_t rptr, uint64_t wc, uint32_t mask) { return ring_free(rptr & mask, ring_idx(wc, mask), mask); }
constexpr bool ring_has_space(uint32_t freeDw, uint32_t need) { return need <= 0xFFFFu && freeDw >= need + kRingSlack; }
constexpr uint32_t ring_advance(uint32_t wptr, uint32_t n, uint32_t mask) { return (wptr + n) & mask; }
// 3 (CONTEXT_CONTROL) + 4 per IB + 8 for the kernel seqno RELEASE_MEM + 8 for the user fence when asked.
constexpr uint32_t submit_dwords(uint32_t nIbs, bool hasFence) { return 3u + 4u * nIbs + 8u + (hasFence ? 8u : 0u); }
static_assert(submit_dwords(RDNA4N_MAX_IBS, true) == 275u, "the contract's 275 dwords for n = 64");
// MEC compute ring: no CONTEXT_CONTROL; 4 per IB + 8 for kernel seqno RELEASE_MEM + 8 for optional user fence.
constexpr uint32_t compute_submit_dwords(uint32_t nIbs, bool hasFence) { return 4u * nIbs + 8u + (hasFence ? 8u : 0u); }
static_assert(compute_submit_dwords(RDNA4N_MAX_IBS, true) == 272u, "MEC compute submit fits in 272 dwords for n = 64");

// ---- the HUNG latch -------------------------------------------------------------------------------------------------------------
constexpr uint64_t kHangNs = 2000000000ull;
struct Hang { uint64_t lastRetired; uint64_t tProgress; bool hung; };
// Record what a call saw: any advance of `retired` restarts the clock; an idle ring keeps it restarting (the clock starts at the KICK that
// makes the ring busy, hang_kick).
inline void hang_note(Hang &h, uint64_t retired, uint64_t emitted, uint64_t now) {
    if (retired != h.lastRetired) { h.lastRetired = retired; h.tProgress = now; }
    else if (retired >= emitted) h.tProgress = now;
}
// Called when a submit is about to make the ring busy: if it was idle, the clock starts now.
inline void hang_kick(Hang &h, uint64_t retired, uint64_t emittedBefore, uint64_t now) { if (retired >= emittedBefore) h.tProgress = now; }
constexpr bool hang_expired(const Hang &h, uint64_t retired, uint64_t emitted, uint64_t now) {
    return retired < emitted && now >= h.tProgress && now - h.tProgress >= kHangNs;
}
// One call's evaluation (rule 6.3b): true when THIS call detects the hang and latches it. An already-latched state is not a detection.
inline bool hang_detect(Hang &h, uint64_t retired, uint64_t emitted, uint64_t now) {
    if (h.hung) return false;
    hang_note(h, retired, emitted, now);
    if (!hang_expired(h, retired, emitted, now)) return false;
    h.hung = true;
    return true;
}
// A bounded internal wait that reached its 2 s bound (rule 6.3a) latches the same state.
inline bool hang_latch_wait(Hang &h) { if (h.hung) return false; h.hung = true; return true; }
// What a GPU-dependent call returns: the detecting call Timeout, every later call Aborted.
constexpr uint32_t hang_rc(bool hungBefore, bool detectedNow) { return hungBefore ? kAborted : (detectedNow ? kTimeout : kOk); }

// ---- WaitSeq ----------------------------------------------------------------------------------------------------------------------
// Resolve the input seqno. 0 -> idle at once (*resolved = 0); LAST -> the seq emitted at entry; a future seqno -> BadArg.
inline uint32_t wait_resolve(uint64_t target, uint64_t emitted, uint64_t *resolved) {
    if (target == RDNA4N_SEQ_LAST) { *resolved = emitted; return kOk; }
    if (target > emitted) return kBadArg;
    *resolved = target;
    return kOk;
}
constexpr uint64_t wait_timeout_ns(uint64_t t) { return t > kWaitCapNs ? kWaitCapNs : t; }
// retired as read from the slot, never above what was emitted (a corrupt slot must not retire work that was never queued).
constexpr uint64_t retired_clamped(uint64_t slot, uint64_t emitted) { return slot > emitted ? emitted : slot; }

// ---- the Submit packet builder ----------------------------------------------------------------------------------------------------
// One RELEASE_MEM in upstream emit_fence form: GCR SEQ | GL2_WB, CACHE_FLUSH_AND_INV_TS, DATA_SEL 2 (64-bit), INT_SEL 0. 8 dwords.
inline uint32_t emit_release_mem(uint32_t *o, uint64_t addr, uint64_t data) {
    o[0] = amdgpu::cp_p3(amdgpu::kP3_RELEASE_MEM, 6);
    o[1] = amdgpu::pm4_release_mem_dw1();
    o[2] = amdgpu::pm4_release_mem_dw2(amdgpu::kPM4RMDataSel64, amdgpu::kPM4RMIntSelNone);
    o[3] = (uint32_t)(addr & 0xFFFFFFF8u);
    o[4] = (uint32_t)(addr >> 32);
    o[5] = (uint32_t)(data & 0xFFFFFFFFu);
    o[6] = (uint32_t)(data >> 32);
    o[7] = 0u;
    return 8u;
}
// The whole Submit, in the contract's order: CONTEXT_CONTROL, each IB (VA canonical, control = dwords | vmid << 24), the user fence,
// THEN the kernel seqno (so a retired seqno implies the user fence landed), then nothing. Returns the dword count, or 0 (and writes
// nothing beyond `cap`) when the arguments are unusable: n out of range, a misaligned fence/seq address, or a too-small buffer.
inline uint32_t build_submit(uint32_t *o, uint32_t cap, const uint64_t *ibVa, const uint32_t *ibBytes, uint32_t n, uint32_t vmid,
                             bool hasFence, uint64_t fenceAddr, uint64_t seqAddr, uint64_t seq) {
    if (n < 1u || n > RDNA4N_MAX_IBS || vmid > 15u || (seqAddr & 7ull) != 0ull || (hasFence && (fenceAddr & 7ull) != 0ull)) return 0u;
    const uint32_t need = submit_dwords(n, hasFence);
    if (cap < need) return 0u;
    uint32_t k = 0;
    o[k++] = amdgpu::cp_p3(amdgpu::kP3_CONTEXT_CONTROL, 1);
    o[k++] = 0x80000000u;                                          // load_enable only, as cp_submit_ib / emit_cntxcntl
    o[k++] = 0u;
    for (uint32_t i = 0; i < n; i++) {
        o[k++] = amdgpu::cp_p3(amdgpu::kP3_INDIRECT_BUFFER, 2);    // no VALID bit: gfx_v12_0_ring_emit_ib_gfx
        o[k++] = (uint32_t)(ibVa[i] & 0xFFFFFFFFu);
        o[k++] = (uint32_t)(ibVa[i] >> 32);
        o[k++] = (ibBytes[i] / 4u) | (vmid << 24);
    }
    if (hasFence) k += emit_release_mem(o + k, fenceAddr, seq);
    k += emit_release_mem(o + k, seqAddr, seq);
    return k == need ? k : 0u;
}
// MEC compute Submit: no CONTEXT_CONTROL, INDIRECT_BUFFER carries kP3_INDIRECT_BUFFER_VALID, optional user fence gets
// tagged fenceData, trailing kernel seqno slot gets monotonic raw seqRaw.
inline uint32_t build_compute_submit(uint32_t *o, uint32_t cap, const uint64_t *ibVa, const uint32_t *ibBytes, uint32_t n, uint32_t vmid,
                                     bool hasFence, uint64_t fenceAddr, uint64_t fenceData, uint64_t seqAddr, uint64_t seqRaw) {
    if (n < 1u || n > RDNA4N_MAX_IBS || vmid > 15u || (seqAddr & 7ull) != 0ull || (hasFence && (fenceAddr & 7ull) != 0ull)) return 0u;
    const uint32_t need = compute_submit_dwords(n, hasFence);
    if (cap < need) return 0u;
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        o[k++] = amdgpu::cp_p3(amdgpu::kP3_INDIRECT_BUFFER, 2);
        o[k++] = (uint32_t)(ibVa[i] & 0xFFFFFFFFu);
        o[k++] = (uint32_t)(ibVa[i] >> 32);
        o[k++] = amdgpu::kP3_INDIRECT_BUFFER_VALID | (ibBytes[i] / 4u) | (vmid << 24);
    }
    if (hasFence) k += emit_release_mem(o + k, fenceAddr, fenceData);
    k += emit_release_mem(o + k, seqAddr, seqRaw);
    return k == need ? k : 0u;
}

// ---- the fence window (16 GART pages for GTT fence targets) ---------------------------------------------------------------------
struct FenceSlot { uint32_t handle; uint32_t page; uint8_t used; };
// The slot already bound to (handle, page) or the first free one; -1 when the window is full. *isNew tells the caller to bind.
inline int fence_slot_pick(const FenceSlot *s, uint32_t n, uint32_t handle, uint32_t page, bool *isNew) {
    int freeIdx = -1;
    for (uint32_t i = 0; i < n; i++) {
        if (s[i].used && s[i].handle == handle && s[i].page == page) { *isNew = false; return (int)i; }
        if (!s[i].used && freeIdx < 0) freeIdx = (int)i;
    }
    *isNew = true;
    return freeIdx;
}
// The VMID-0 address of a fence: a VRAM BO is addressed by its MC address; a GTT BO through the window slot.
constexpr uint64_t fence_addr_vram(uint64_t mc, uint32_t off) { return mc + off; }
constexpr uint64_t fence_addr_gtt(uint64_t windowMc, uint32_t slot, uint32_t off) { return windowMc + (uint64_t)slot * kPage + (off & (kPage - 1u)); }

} // namespace s1c
} // namespace rdna4native
