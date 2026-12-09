// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetResRegistry + refcounted GarnetSharedVramBo + GarnetOffsetProber
// kernel wiring + lock-safe GART-staged SDMA pageon/pageoff + GRNT ABI 2.2
// selectors 59 (IOACCEL_RES_IMPORT) and 60 (IOACCEL_RES_SYNC_STATE).
//
// Lock discipline (docs/INVARIANTS.md):
//   IOSurface::lockSurface -> deviceCacheControl -> pageoff (57) ->
//   gResRegLock (leaf, ALWAYS dropped before wire/SDMA/wait/Ranks 0..4) ->
//   IOMemoryDescriptor::prepare (outside all Garnet locks) ->
//   gIoAccelStageLock -> ScopedGfxOffGuard (Rank 0) -> gVmidLock (Rank 2, first-use) ->
//   gSdmaLock (Rank 3) -> gTlbLock (Rank 4).

#include "garnet_ioaccel_res.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/task.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "../GarnetMetalOps.h"
#include "amdgpu_log.h"
#include "garnet_ioaccel_offsets_pure.h"
#include "garnet_ioaccel_res_pure.h"
#include "garnet_latch_pure.h"
#include "garnet_submit_internal.hpp"
#include "native_disp_pure.h"

#define IORES_LOG(fmt, ...) AMDGPU_LOG("ioaccel-res", fmt, ##__VA_ARGS__)

// Exported via com.apple.kpi.unsupported (imported by IOPCIFamily / IONDRVSupport);
// provides fault-free kernel page-table validation before any probed memory read.
extern "C" {
typedef void *garnet_pmap_t;
extern garnet_pmap_t kernel_pmap;
extern uint32_t pmap_find_phys(garnet_pmap_t pmap, addr64_t va);
}

namespace amdgpu {
namespace ioaccel_res {

namespace {

using namespace garnet_ioaccel;

constexpr uint32_t kResTableCap       = 2048u;
constexpr uint32_t kVmTableCap        = 1024u;
constexpr uint32_t kStageMaxPages     = kPagingStageChunkBytes >> kPageShift; // 4096 pages = 16 MiB
constexpr uint32_t kBar0BounceBytes   = 4096u;
constexpr uint64_t kKernelMinPtr      = 0xFFFFFF7F00000000ull;
constexpr uint64_t kKernelMaxPtr      = 0xFFFFFFFFFFFFF000ull;

struct GarnetSharedVramBo {
    volatile uint32_t refcnt                 { 0u };
    VRAMAllocation    vram                   {};
    uint64_t          gpu_mc                 { 0ull };
    uint64_t          size                   { 0ull };
    uint32_t          vram_pitch             { 0u };
    uint32_t          width                  { 0u };
    uint32_t          height                 { 0u };
    uint32_t          surf_bpr               { 0u };
    uint32_t          iosurface_id           { 0u };
    bool              vis                    { false };
    bool              vram_valid             { false };
    bool              gpu_dirty              { false };
    uint32_t          last_synced_seed       { 0u };
    uint64_t          write_gen              { 0ull };
    uint64_t          producer_fence_token   { 0ull };
    uint64_t          producer_fence_value   { 0ull };
    uint64_t          producer_session_token { 0ull };
    uint32_t          producer_syncobj_h     { 0u };
    uint64_t          producer_gfx_seq       { 0ull };
    uint64_t          producer_kcq_seq       { 0ull };
};

struct GarnetVmEntry {
    bool                inUse    { false };
    void               *vm_self  { nullptr };
    GarnetSharedVramBo *bo       { nullptr };
};

struct GarnetResEntry {
    bool                inUse         { false };
    void               *res_self      { nullptr };
    void               *vm_self       { nullptr };
    void               *sysmem_ptr    { nullptr };
    void               *md_ptr        { nullptr };
    void               *surf_ptr      { nullptr };
    task_t              owner_task    { nullptr };
    uint32_t            resource_id   { 0u };
    uint32_t            iosurface_id  { 0u };
    uint32_t            width         { 0u };
    uint32_t            height        { 0u };
    uint32_t            surf_bpr      { 0u };
    uint32_t            vram_pitch    { 0u };
    uint32_t            prepare_depth { 0u };
    GarnetSharedVramBo *bo            { nullptr };
};

struct MetaCache {
    volatile uint32_t  inited          { 0u };
    const OSMetaClass *sysMem          { nullptr };
    const OSMetaClass *vidMem          { nullptr };
    const OSMetaClass *memDesc         { nullptr };
    const OSMetaClass *ioSurface       { nullptr };
    const OSMetaClass *res2            { nullptr };
    const OSMetaClass *accel2          { nullptr };
    uint64_t           osMetaGetMetaFn { 0ull };
    uint32_t           resSize         { 0u };
    uint32_t           vmSize          { 0u };
    uint32_t           smSize          { 0u };
    uint32_t           surfSize        { 0u };
};

// Global state: gResRegLock is strictly a leaf metadata lock; gIoAccelStageLock
// serializes the 16 MiB GART paging window outside Ranks 0..4.
IOLock            *gResRegLock        { nullptr };
IOLock            *gIoAccelStageLock  { nullptr };
volatile uint32_t  gBootLatch         { rdna4latch::kLatchUnset };
volatile uint32_t  gFailLogged        { 0u };
volatile uint32_t  gValidLogged       { 0u };
MetaCache          gMeta              {};
GarnetOffsetProber gProber            {};
GarnetResEntry    *gResTable          { nullptr };
GarnetVmEntry     *gVmTable           { nullptr };
uint64_t           gIoAccelStageGartMc { 0ull };
uint64_t          *gIoAccelStagePages { nullptr };

inline bool kptr_ok_u64(uint64_t p) {
    return p >= kKernelMinPtr && p < kKernelMaxPtr;
}

inline bool kptr_aligned(uint64_t p) {
    return kptr_ok_u64(p) && (p & 7ull) == 0ull;
}

inline bool kptr_aligned_ptr(const void *p) {
    return kptr_aligned(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)));
}

// Verify every 4 KiB page spanned by [addr, addr + len - 1] is currently mapped in
// kernel_pmap before touching it; prevents #PF on sentinels (-1/-8) or guard pages.
bool safe_kv_mapped(uint64_t addr, size_t len) {
    if (!kernel_pmap || len == 0u || len > 0x1000u ||
        addr < kKernelMinPtr || addr >= kKernelMaxPtr ||
        addr > kKernelMaxPtr - static_cast<uint64_t>(len)) {
        return false;
    }
    const uint64_t firstPage = addr & ~0xFFFull;
    const uint64_t lastPage  = (addr + static_cast<uint64_t>(len) - 1ull) & ~0xFFFull;
    for (uint64_t pg = firstPage; ; pg += 0x1000ull) {
        if (pmap_find_phys(kernel_pmap, static_cast<addr64_t>(pg)) == 0u) {
            return false;
        }
        if (pg == lastPage) break;
    }
    return true;
}

bool safe_kv_read(uint64_t addr, void *dst, size_t len) {
    if (!dst || !safe_kv_mapped(addr, len)) return false;
    memcpy(dst, reinterpret_cast<const void *>(static_cast<uintptr_t>(addr)), len);
    return true;
}

void ensure_locks() {
    if (!__atomic_load_n(&gResRegLock, __ATOMIC_ACQUIRE)) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, &gResRegLock)) {
            IOLockFree(l);
        }
    }
    if (!__atomic_load_n(&gIoAccelStageLock, __ATOMIC_ACQUIRE)) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, &gIoAccelStageLock)) {
            IOLockFree(l);
        }
    }
}

bool ensure_tables_locked() {
    if (!gResTable) {
        gResTable = static_cast<GarnetResEntry *>(IOMalloc(sizeof(GarnetResEntry) * kResTableCap));
        if (!gResTable) return false;
        bzero(gResTable, sizeof(GarnetResEntry) * kResTableCap);
    }
    if (!gVmTable) {
        gVmTable = static_cast<GarnetVmEntry *>(IOMalloc(sizeof(GarnetVmEntry) * kVmTableCap));
        if (!gVmTable) return false;
        bzero(gVmTable, sizeof(GarnetVmEntry) * kVmTableCap);
    }
    return true;
}

bool boot_enabled() {
    uint32_t v = __atomic_load_n(&gBootLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-ioaccel-res", &arg, sizeof(arg));
        const uint32_t next = ioaccel_res_boot_enabled(present, arg)
                                  ? rdna4latch::kLatchOn
                                  : rdna4latch::kLatchOff;
        __atomic_store_n(&gBootLatch, next, __ATOMIC_RELEASE);
        v = next;
    }
    return v == rdna4latch::kLatchOn;
}

const OSMetaClass *lookup_meta(const char *name) {
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(name);
    if (!sym) return nullptr;
    const OSMetaClass *mc = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return mc;
}

bool ensure_meta_cache() {
    if (__atomic_load_n(&gMeta.inited, __ATOMIC_ACQUIRE) != 0u) {
        return gMeta.sysMem && gMeta.vidMem && gMeta.memDesc &&
               gMeta.ioSurface && gMeta.res2 && gMeta.accel2;
    }
    const OSMetaClass *sm   = lookup_meta("IOAccelSysMemory");
    const OSMetaClass *vm   = lookup_meta("IOAccelVidMemory");
    const OSMetaClass *md   = lookup_meta("IOMemoryDescriptor");
    const OSMetaClass *surf = lookup_meta("IOSurface");
    const OSMetaClass *r2   = lookup_meta("IOAccelResource2");
    const OSMetaClass *acc  = lookup_meta("IOGraphicsAccelerator2");
    if (!sm || !vm || !md || !surf || !r2 || !acc) {
        return false;
    }
    gMeta.sysMem    = sm;
    gMeta.vidMem    = vm;
    gMeta.memDesc   = md;
    gMeta.ioSurface = surf;
    gMeta.res2      = r2;
    gMeta.accel2    = acc;
    uint64_t metaVt = 0ull, metaGetFn = 0ull;
    if (safe_kv_read(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(r2)), &metaVt, sizeof(metaVt)) &&
        kptr_aligned(metaVt) &&
        safe_kv_read(metaVt + 7ull * 8ull, &metaGetFn, sizeof(metaGetFn)) &&
        kptr_ok_u64(metaGetFn)) {
        gMeta.osMetaGetMetaFn = metaGetFn;
    }
    gMeta.resSize   = r2->getClassSize();
    gMeta.vmSize    = vm->getClassSize();
    gMeta.smSize    = sm->getClassSize();
    gMeta.surfSize  = surf->getClassSize();
    __atomic_store_n(&gMeta.inited, 1u, __ATOMIC_RELEASE);
    return true;
}

// Every OSMetaClass subclass in XNU, SysKC, AuxKC, and BootKC (including
// AccelLateMetaClass) inherits OSMetaClass::getMetaClass() at vtable slot 7.
// Matching mcVt[7] == gMeta.osMetaGetMetaFn proves mcAddr is a real OSMetaClass*
// without executing any indirect call.
bool is_known_metaclass_ptr(uint64_t mcAddr) {
    if (!kptr_aligned(mcAddr) || gMeta.osMetaGetMetaFn == 0ull) return false;
    uint64_t mcVt = 0ull;
    if (!safe_kv_read(mcAddr, &mcVt, sizeof(mcVt)) || !kptr_aligned(mcVt)) return false;
    if (mcVt < kKernelMinPtr + 16ull) return false;
    uint64_t hdr[2] {};
    if (!safe_kv_read(mcVt - 16ull, hdr, sizeof(hdr)) || hdr[0] != 0ull || hdr[1] != 0ull) {
        return false;
    }
    uint64_t fn7 = 0ull;
    if (!safe_kv_read(mcVt + 7ull * 8ull, &fn7, sizeof(fn7))) return false;
    return fn7 == gMeta.osMetaGetMetaFn;
}

// Fault-free, zero-indirect-call OSMetaClass type check:
// 1. Validate every accessed page via pmap_find_phys(kernel_pmap, page).
// 2. Verify Itanium C++ vtable header (offset_to_top==0, rtti==0).
// 3. Statically decode getMetaClass() x86-64 stub at vt[7] (leaq/movq disp(%rip),%rax)
//    without ever executing an indirect call through an unvalidated pointer.
// 4. Verify decoded OSMetaClass* vtable matches Apple/Garnet OSMetaClass before walking
//    the non-virtual OSMetaClass::getSuperClass() chain.
bool safe_is_meta(uint64_t addr, const OSMetaClass *targetMeta) {
    if (!targetMeta || !kptr_aligned(addr)) return false;

    uint64_t vptr = 0ull;
    if (!safe_kv_read(addr, &vptr, sizeof(vptr)) || !kptr_aligned(vptr)) return false;
    if (vptr < kKernelMinPtr + 16ull) return false;

    uint64_t vtHdr[2] {};
    if (!safe_kv_read(vptr - 16ull, vtHdr, sizeof(vtHdr))) return false;
    if (vtHdr[0] != 0ull || vtHdr[1] != 0ull) return false;

    uint64_t getMetaFn = 0ull;
    if (!safe_kv_read(vptr + 7ull * 8ull, &getMetaFn, sizeof(getMetaFn)) ||
        !kptr_ok_u64(getMetaFn)) {
        return false;
    }

    uint8_t stub[16] {};
    if (!safe_kv_read(getMetaFn, stub, sizeof(stub))) return false;

    uint64_t symAddr = 0ull;
    bool isIndirect = false;
    if (!decode_x86_get_metaclass_stub(getMetaFn, stub, &symAddr, &isIndirect)) {
        return false;
    }

    uint64_t mcAddr = symAddr;
    if (isIndirect) {
        if (!kptr_aligned(symAddr) || !safe_kv_read(symAddr, &mcAddr, sizeof(mcAddr))) {
            return false;
        }
    }
    if (!kptr_aligned(mcAddr)) return false;

    const uint64_t targetAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(targetMeta));
    if (mcAddr == targetAddr) return true;

    for (uint32_t depth = 0u; depth < 16u && kptr_aligned(mcAddr); ++depth) {
        if (mcAddr == targetAddr) return true;
        if (!is_known_metaclass_ptr(mcAddr) || !safe_kv_mapped(mcAddr, sizeof(OSMetaClass))) {
            return false;
        }
        const OSMetaClass *mc = reinterpret_cast<const OSMetaClass *>(static_cast<uintptr_t>(mcAddr));
        const OSMetaClass *sup = mc->getSuperClass();
        mcAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sup));
    }
    return false;
}

struct KernelMetaReader {
    bool rd64(uint64_t addr, uint64_t *out) const {
        return out && safe_kv_read(addr, out, sizeof(*out));
    }
    bool rd32(uint64_t addr, uint32_t *out) const {
        return out && safe_kv_read(addr, out, sizeof(*out));
    }
    bool is_kptr(uint64_t p) const      { return kptr_aligned(p) && safe_kv_mapped(p, 8u); }
    bool is_sysmem(uint64_t p) const    { return safe_is_meta(p, gMeta.sysMem); }
    bool is_vidmem(uint64_t p) const    { return safe_is_meta(p, gMeta.vidMem); }
    bool is_md(uint64_t p) const        { return safe_is_meta(p, gMeta.memDesc); }
    bool is_iosurface(uint64_t p) const { return safe_is_meta(p, gMeta.ioSurface); }
    bool is_resource2(uint64_t p) const { return safe_is_meta(p, gMeta.res2); }
    bool is_accel(uint64_t p) const     { return safe_is_meta(p, gMeta.accel2); }
};

// Tier 1 virtual getter: IOAccelMemory::getLength() at verified vtable slot 36.
uint64_t ioaccel_mem_get_length(void *memObj) {
    if (!kptr_aligned_ptr(memObj)) return 0ull;
    const uint64_t objAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(memObj));
    uint64_t vtAddr = 0ull;
    uint64_t fnAddr = 0ull;
    if (!safe_kv_read(objAddr, &vtAddr, sizeof(vtAddr)) || !kptr_aligned(vtAddr)) return 0ull;
    if (!safe_kv_read(vtAddr + 36ull * 8ull, &fnAddr, sizeof(fnAddr)) || !kptr_ok_u64(fnAddr)) {
        return 0ull;
    }
    using GetLenFn = uint64_t (*)(const void *);
    return reinterpret_cast<GetLenFn>(static_cast<uintptr_t>(fnAddr))(memObj);
}

void log_prober_transition(const GarnetOffsetProber &p) {
    if (p.is_failed() && OSCompareAndSwap(0u, 1u, &gFailLogged)) {
        IORES_LOG("offset prober FAIL-CLOSED: field=%s matches=%u (falling back to legacy SysMem shortcut)",
                  probe_field_name(p.fail_field), p.fail_matches);
    } else if (p.is_valid() && OSCompareAndSwap(0u, 1u, &gValidLogged)) {
        IORES_LOG("offset prober VALID: res_sz=0x%x vm_sz=0x%x sm_sz=0x%x surf_sz=0x%x "
                  "sysmem=+0x%x vidmem=+0x%x sm_md=+0x%x dc=+0x%x dc_surf=+0x%x vm_res=+0x%x "
                  "surf_w=+0x%x surf_h=+0x%x surf_bpr=+0x%x surf_id=+0x%x",
                  p.off.res_size, p.off.vm_size, p.off.sm_size, p.off.surf_size,
                  p.off.off_res_sysmem, p.off.off_res_vidmem, p.off.off_sm_md,
                  p.off.off_res_dc, p.off.off_dc_surf, p.off.off_vm_res,
                  p.off.off_surf_w, p.off.off_surf_h, p.off.off_surf_bpr, p.off.off_surf_id);
    }
}

inline void retain_bo(GarnetSharedVramBo *bo) {
    if (bo) __atomic_add_fetch(&bo->refcnt, 1u, __ATOMIC_RELAXED);
}

void release_bo_internal(GarnetSharedVramBo *bo, bool leak) {
    if (!bo) return;
    if (__atomic_sub_fetch(&bo->refcnt, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    if (!leak && !n1c_hung() && gCtx && bo->vram.size != 0ull) {
        const uint64_t gfxE = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        const uint64_t kcqE = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
        vram_reclaim_or_defer(bo->vram, !bo->vis, gfxE, kcqE, false);
    }
    IOFree(bo, sizeof(GarnetSharedVramBo));
}

GarnetVmEntry *find_vm_locked(void *vmSelf) {
    if (!gVmTable || !vmSelf) return nullptr;
    for (uint32_t i = 0u; i < kVmTableCap; ++i) {
        if (gVmTable[i].inUse && gVmTable[i].vm_self == vmSelf) return &gVmTable[i];
    }
    return nullptr;
}

GarnetResEntry *find_res_locked(void *resSelf) {
    if (!gResTable || !resSelf) return nullptr;
    for (uint32_t i = 0u; i < kResTableCap; ++i) {
        if (gResTable[i].inUse && gResTable[i].res_self == resSelf) return &gResTable[i];
    }
    return nullptr;
}

GarnetResEntry *alloc_or_find_res_locked(void *resSelf) {
    if (!ensure_tables_locked() || !resSelf) return nullptr;
    GarnetResEntry *freeSlot = nullptr;
    for (uint32_t i = 0u; i < kResTableCap; ++i) {
        if (gResTable[i].inUse && gResTable[i].res_self == resSelf) return &gResTable[i];
        if (!gResTable[i].inUse && !freeSlot) freeSlot = &gResTable[i];
    }
    if (freeSlot) {
        bzero(freeSlot, sizeof(*freeSlot));
        freeSlot->inUse = true;
        freeSlot->res_self = resSelf;
    }
    return freeSlot;
}

// ---- GART-staged SDMA & BAR0 visible paging helpers ------------------------

IOReturn ensure_paging_stage_locked(BringupContext &ctx, uint64_t *outStageMc) {
    if (!outStageMc || !ctx.dev || !ctx.gmc.inited) return kIOReturnNotReady;
    if (!gIoAccelStagePages) {
        gIoAccelStagePages = static_cast<uint64_t *>(
            IOMalloc(static_cast<size_t>(kStageMaxPages) * sizeof(uint64_t)));
        if (!gIoAccelStagePages) return kIOReturnNoMemory;
    }
    if (gIoAccelStageGartMc == 0ull) {
        ScopedLock vl(gVmidLock);
        if (gIoAccelStageGartMc == 0ull) {
            const uint64_t stageBytes = static_cast<uint64_t>(kStageMaxPages) * kPage;
            if (ctx.gmc.gart_bump_offset < kPage) ctx.gmc.gart_bump_offset = kPage;
            if (ctx.gmc.gart_bump_offset + stageBytes > ctx.gmc.gart_size) {
                return kIOReturnNoSpace;
            }
            gIoAccelStageGartMc = ctx.gmc.gart_start + ctx.gmc.gart_bump_offset;
            ctx.gmc.gart_bump_offset += stageBytes;
        }
    }
    *outStageMc = gIoAccelStageGartMc;
    return kIOReturnSuccess;
}

IOReturn map_md_slice_to_gart(BringupContext &ctx, IOMemoryDescriptor *md,
                              uint64_t mdByteOff, uint64_t byteLen,
                              uint64_t stageMc, uint64_t *pageScratch,
                              uint32_t *outMappedPages, uint32_t *outFirstPageOff) {
    if (!md || !pageScratch || !outMappedPages || !outFirstPageOff || byteLen == 0ull) {
        return kIOReturnBadArgument;
    }
    const uint64_t alignedOff = mdByteOff & ~static_cast<uint64_t>(kPage - 1ull);
    const uint32_t pageOff    = static_cast<uint32_t>(mdByteOff - alignedOff);
    const uint64_t spanBytes  = align_up_page(static_cast<uint64_t>(pageOff) + byteLen);
    const uint32_t nPages     = static_cast<uint32_t>(spanBytes >> kPageShift);
    if (nPages == 0u || nPages > kStageMaxPages) return kIOReturnBadArgument;

    const uint64_t dramTop = __atomic_load_n(&gHostDramTop, __ATOMIC_ACQUIRE);
    uint32_t pIdx = 0u;
    uint64_t curOff = alignedOff;
    while (pIdx < nPages) {
        IOByteCount segLen = 0;
        const addr64_t pa = md->getPhysicalSegment(
            static_cast<IOByteCount>(curOff), &segLen, kIOMemoryMapperNone);
        if (pa == 0 || segLen == 0) return kIOReturnNotReadable;
        const uint64_t basePa = static_cast<uint64_t>(pa) & ~static_cast<uint64_t>(kPage - 1ull);
        const uint64_t subOff = static_cast<uint64_t>(pa) - basePa;
        uint64_t avail = static_cast<uint64_t>(segLen) + subOff;
        uint64_t stepPa = basePa;
        while (avail >= kPage && pIdx < nPages) {
            if ((dramTop != 0ull && rdna4_rt_refuse(stepPa, dramTop) != RDNA4_RT_ACCEPT) ||
                !sysmem_ramtop_range_allowed(stepPa, kPage)) {
                return kIOReturnNotPermitted;
            }
            pageScratch[pIdx++] = stepPa;
            stepPa += kPage;
            curOff += kPage;
            avail -= kPage;
        }
        if (avail > 0ull && avail < kPage && pIdx < nPages) {
            // Tail sub-page fragment at the end of descriptor.
            if ((dramTop != 0ull && rdna4_rt_refuse(stepPa, dramTop) != RDNA4_RT_ACCEPT) ||
                !sysmem_ramtop_range_allowed(stepPa, kPage)) {
                return kIOReturnNotPermitted;
            }
            pageScratch[pIdx++] = stepPa;
            curOff += kPage;
        }
    }

    const uint64_t firstPte = (stageMc - ctx.gmc.gart_start) >> kPageShift;
    const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
    if (!bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(nPages) * 8ull)) {
        return kIOReturnNoSpace;
    }
    for (uint32_t i = 0u; i < nPages; ++i) {
        const uint64_t pte = (pageScratch[i] & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
        WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, pte);
    }

    ScopedGfxOffGuard gfxGuard(*ctx.dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    ScopedLock tlb(gTlbLock);
    storeFence();
    (void)gmc_hdp_flush(*ctx.dev);
    const IOReturn fl = gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
    if (fl != kIOReturnSuccess) return fl;

    *outMappedPages = nPages;
    *outFirstPageOff = pageOff;
    return kIOReturnSuccess;
}

void unmap_gart_slice(BringupContext &ctx, uint64_t stageMc, uint32_t nPages) {
    if (!ctx.dev || stageMc == 0ull || ctx.gmc.dummy_page_bus == 0ull ||
        nPages == 0u || nPages > kStageMaxPages) {
        return;
    }
    const uint64_t firstPte = (stageMc - ctx.gmc.gart_start) >> kPageShift;
    const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
    if (!bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(nPages) * 8ull)) return;
    const uint64_t dummyPte = (ctx.gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
    for (uint32_t i = 0u; i < nPages; ++i) {
        WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, dummyPte);
    }
    ScopedGfxOffGuard gfxGuard(*ctx.dev);
    if (!gfxGuard.ok()) return;
    ScopedLock tlb(gTlbLock);
    storeFence();
    (void)gmc_hdp_flush(*ctx.dev);
    (void)gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
}

IOReturn bar0_fallback_transfer(BringupContext &ctx, IOMemoryDescriptor *md,
                                uint64_t vramMc, uint64_t boSize,
                                const TransferPlan &plan, bool vramToSys) {
    if (!ctx.dev || !md || !ctx.dev->vramBase || vramMc < ctx.gmc.vram_start) {
        return kIOReturnNotReady;
    }
    const uint64_t vramOff = vramMc - ctx.gmc.vram_start;
    if (!bar0_range_ok(*ctx.dev, vramOff, boSize)) return kIOReturnNoSpace;

    uint8_t *bounce = static_cast<uint8_t *>(IOMalloc(kBar0BounceBytes));
    if (!bounce) return kIOReturnNoMemory;

    auto *vramBase = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(ctx.dev->vramBase)) + vramOff;
    if (vramToSys) {
        amdgpu_hdp_invalidate(*ctx.dev);
    }

    auto copySpan = [&](uint64_t vOff, uint64_t mOff, uint64_t len) -> bool {
        uint64_t done = 0ull;
        while (done < len) {
            const uint32_t chunk = static_cast<uint32_t>(
                (len - done > kBar0BounceBytes) ? kBar0BounceBytes : (len - done));
            if (vramToSys) {
                memcpy(bounce, vramBase + vOff + done, chunk);
                if (md->writeBytes(static_cast<IOByteCount>(mOff + done), bounce, chunk) != chunk) {
                    return false;
                }
            } else {
                if (md->readBytes(static_cast<IOByteCount>(mOff + done), bounce, chunk) != chunk) {
                    return false;
                }
                memcpy(vramBase + vOff + done, bounce, chunk);
            }
            done += chunk;
        }
        return true;
    };

    bool ok = true;
    if (plan.bulkLinear) {
        ok = copySpan(0ull, 0ull, plan.totalBytes);
    } else {
        for (uint32_t y = 0u; y < plan.rows; ++y) {
            const uint64_t vOff = static_cast<uint64_t>(y) * plan.vramPitch;
            const uint64_t mOff = static_cast<uint64_t>(y) * plan.surfBpr;
            if (!copySpan(vOff, mOff, plan.rowBytes)) {
                ok = false;
                break;
            }
        }
    }

    if (!vramToSys && ok) {
        storeFence();
        (void)gmc_hdp_flush(*ctx.dev);
    }
    IOFree(bounce, kBar0BounceBytes);
    return ok ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn sdma_staged_transfer(BringupContext &ctx, IOMemoryDescriptor *md,
                              uint64_t vramMc, uint64_t boSize,
                              const TransferPlan &plan, bool vramToSys) {
    if (!gIoAccelStageLock) return kIOReturnNotReady;
    ScopedLock stageLk(gIoAccelStageLock);

    uint64_t stageMc = 0ull;
    IOReturn kr = ensure_paging_stage_locked(ctx, &stageMc);
    if (kr != kIOReturnSuccess) return kr;

    const uint64_t maxChunkBytes = static_cast<uint64_t>(kStageMaxPages - 1u) * kPage;
    if (plan.bulkLinear) {
        uint64_t off = 0ull;
        while (off < plan.totalBytes) {
            uint64_t chunk = plan.totalBytes - off;
            if (chunk > maxChunkBytes) chunk = maxChunkBytes;
            if (chunk > kSDMACopyLinearMaxBytes) chunk = kSDMACopyLinearMaxBytes;

            uint32_t nPages = 0u, pgOff = 0u;
            kr = map_md_slice_to_gart(ctx, md, off, chunk, stageMc,
                                      gIoAccelStagePages, &nPages, &pgOff);
            if (kr != kIOReturnSuccess) return kr;

            const uint64_t sysMc = stageMc + pgOff;
            const uint64_t src = vramToSys ? (vramMc + off) : sysMc;
            const uint64_t dst = vramToSys ? sysMc : (vramMc + off);
            kr = n1c_sdma_copy_locked(ctx, src, dst, static_cast<uint32_t>(chunk), 2000000ull);
            unmap_gart_slice(ctx, stageMc, nPages);
            if (kr != kIOReturnSuccess) return kr;
            off += chunk;
        }
        return kIOReturnSuccess;
    }

    // Stride-mismatch row-batched copy: map up to maxChunkBytes of consecutive sysmem rows
    // per GART window setup and issue SDMA linear copy per row.
    const uint32_t rowsPerBatch = (plan.surfBpr > 0u && maxChunkBytes >= plan.surfBpr)
                                      ? static_cast<uint32_t>(maxChunkBytes / plan.surfBpr)
                                      : 1u;
    uint32_t row = 0u;
    while (row < plan.rows) {
        uint32_t batch = plan.rows - row;
        if (batch > rowsPerBatch) batch = rowsPerBatch;
        const uint64_t sysBase = static_cast<uint64_t>(row) * plan.surfBpr;
        const uint64_t sysSpan = static_cast<uint64_t>(batch) * plan.surfBpr;

        uint32_t nPages = 0u, pgOff = 0u;
        kr = map_md_slice_to_gart(ctx, md, sysBase, sysSpan, stageMc,
                                  gIoAccelStagePages, &nPages, &pgOff);
        if (kr != kIOReturnSuccess) return kr;

        for (uint32_t r = 0u; r < batch; ++r) {
            const uint64_t vRow = vramMc + static_cast<uint64_t>(row + r) * plan.vramPitch;
            const uint64_t sRow = stageMc + pgOff + static_cast<uint64_t>(r) * plan.surfBpr;
            const uint64_t src = vramToSys ? vRow : sRow;
            const uint64_t dst = vramToSys ? sRow : vRow;
            kr = n1c_sdma_copy_locked(ctx, src, dst, plan.rowBytes, 2000000ull);
            if (kr != kIOReturnSuccess) {
                unmap_gart_slice(ctx, stageMc, nPages);
                return kr;
            }
        }
        unmap_gart_slice(ctx, stageMc, nPages);
        row += batch;
    }
    return kIOReturnSuccess;
}

struct PagingSnap {
    GarnetSharedVramBo *bo          { nullptr };
    IOMemoryDescriptor *md          { nullptr };
    uint64_t            gpu_mc      { 0ull };
    uint64_t            size        { 0ull };
    uint32_t            vram_pitch  { 0u };
    uint32_t            surf_bpr    { 0u };
    uint32_t            height      { 0u };
    bool                vis         { false };
    bool                gpu_dirty   { false };
    bool                vram_valid  { false };
    uint32_t            last_seed   { 0u };
    uint64_t            write_gen   { 0ull };
    uint64_t            prod_sess   { 0ull };
    uint32_t            prod_synch  { 0u };
    uint64_t            prod_val    { 0ull };
    uint64_t            prod_gfx    { 0ull };
    uint64_t            prod_kcq    { 0ull };

    PagingSnap() = default;
    PagingSnap(const PagingSnap &) = delete;
    PagingSnap &operator=(const PagingSnap &) = delete;

    // Must be called while holding gResRegLock so concurrent GarnetResource::free
    // cannot release IOAccelSysMemory / IOMemoryDescriptor before unlocked paging.
    void retain_md_locked(void *mdPtr) {
        if (mdPtr) {
            md = static_cast<IOMemoryDescriptor *>(mdPtr);
            md->retain();
        }
    }

    // Must be called strictly OUTSIDE gResRegLock.
    void release_md() {
        if (md) {
            md->release();
            md = nullptr;
        }
    }

    ~PagingSnap() {
        release_md();
    }
};

void wait_producer_bounded(const PagingSnap &sn) {
    if (n1c_hung()) return;
    bool waitedTimeline = false;
    if (sn.prod_sess != 0ull && sn.prod_synch != 0u && sn.prod_val != 0ull && gTimelineMgr.isReady()) {
        rdna4n_timeline_wait_in win {};
        rdna4n_timeline_wait_out wout {};
        win.handle = sn.prod_synch;
        win.target_value = sn.prod_val;
        win.timeout_ns = kProducerWaitTimeoutNs;
        const kern_return_t wkr = gTimelineMgr.waitSync(sn.prod_sess, win, &wout);
        if (wkr == kIOReturnSuccess) {
            waitedTimeline = true;
        }
    }
    if (!waitedTimeline) {
        if (sn.prod_gfx > gfx_seq_read()) {
            (void)wait_gfx_seq(sn.prod_gfx, kProducerWaitTimeoutNs, nullptr);
        }
        if (sn.prod_kcq > kcq_seq_read()) {
            (void)kcq_wait(sn.prod_kcq, kProducerWaitTimeoutNs, nullptr);
        }
    }
}

IOReturn execute_paging_unlocked(const PagingSnap &sn, bool vramToSys, bool *outDidTransfer) {
    if (outDidTransfer) *outDidTransfer = false;
    if (!gCtx || !gCtx->dev || !sn.bo || !sn.md || sn.size == 0ull) {
        return kIOReturnNotReady;
    }
    const bool sdmaReady = gCtx->sdma.instance[0].inited &&
                           gCtx->sdma.instance[0].enabled &&
                           !gCtx->sdma.instance[0].dma_unconfirmed;
    const bool hung = n1c_hung();

    const PagingAction act = vramToSys
        ? decide_pageoff(sn.gpu_dirty, sdmaReady, hung, sn.vis)
        : decide_pageon(sn.last_seed + 1u, sn.last_seed, false, sdmaReady, hung, sn.vis);
    if (act == PagingAction::kSkipNoOp) return kIOReturnSuccess;
    if (act == PagingAction::kFailClosed) return kIOReturnAborted;

    const uint64_t mdLen = static_cast<uint64_t>(sn.md->getLength());
    const TransferPlan plan = plan_paging_transfer(sn.vram_pitch, sn.surf_bpr, sn.height, sn.size, mdLen);
    if (!plan.ok) return kIOReturnBadArgument;

    // Wire IOMemoryDescriptor strictly OUTSIDE gResRegLock and Ranks 0..4.
    const IOReturn prepRc = sn.md->prepare(kIODirectionInOut);
    if (prepRc != kIOReturnSuccess) return prepRc;

    IOReturn xferRc = kIOReturnError;
    if (act == PagingAction::kSdmaTransfer) {
        xferRc = sdma_staged_transfer(*gCtx, sn.md, sn.gpu_mc, sn.size, plan, vramToSys);
        if (xferRc != kIOReturnSuccess && sn.vis) {
            xferRc = bar0_fallback_transfer(*gCtx, sn.md, sn.gpu_mc, sn.size, plan, vramToSys);
        }
    } else if (act == PagingAction::kBar0Fallback) {
        xferRc = bar0_fallback_transfer(*gCtx, sn.md, sn.gpu_mc, sn.size, plan, vramToSys);
    }

    sn.md->complete(kIODirectionInOut);
    if (xferRc == kIOReturnSuccess && outDidTransfer) {
        *outDidTransfer = true;
    }
    return xferRc;
}

// Helper: extract (sysmem, md, vidmem, surf) from a live GarnetResource using discovered offsets.
void extract_res_ptrs_locked(void *resSelf, void **outSm, void **outMd, void **outVm, void **outSurf) {
    if (outSm) *outSm = nullptr;
    if (outMd) *outMd = nullptr;
    if (outVm) *outVm = nullptr;
    if (outSurf) *outSurf = nullptr;
    if (!kptr_aligned_ptr(resSelf) || gProber.is_failed()) return;

    KernelMetaReader rd {};
    const uint64_t resAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resSelf));

    uint64_t smAddr = 0ull;
    if (gProber.off.has_res_sysmem &&
        rd.rd64(resAddr + gProber.off.off_res_sysmem, &smAddr) &&
        rd.is_sysmem(smAddr)) {
        if (outSm) *outSm = reinterpret_cast<void *>(static_cast<uintptr_t>(smAddr));
        uint64_t mdAddr = 0ull;
        if (gProber.off.has_sm_md &&
            rd.rd64(smAddr + gProber.off.off_sm_md, &mdAddr) &&
            rd.is_md(mdAddr)) {
            if (outMd) *outMd = reinterpret_cast<void *>(static_cast<uintptr_t>(mdAddr));
        }
    }

    uint64_t vmAddr = 0ull;
    if (gProber.off.has_res_vidmem &&
        rd.rd64(resAddr + gProber.off.off_res_vidmem, &vmAddr) &&
        rd.is_vidmem(vmAddr)) {
        if (outVm) *outVm = reinterpret_cast<void *>(static_cast<uintptr_t>(vmAddr));
    }

    uint64_t dcAddr = 0ull, surfAddr = 0ull;
    if (gProber.off.has_res_dc &&
        rd.rd64(resAddr + gProber.off.off_res_dc, &dcAddr) &&
        rd.is_kptr(dcAddr) &&
        rd.rd64(dcAddr + gProber.off.off_dc_surf, &surfAddr) &&
        rd.is_iosurface(surfAddr)) {
        if (outSurf) *outSurf = reinterpret_cast<void *>(static_cast<uintptr_t>(surfAddr));
    }
}

bool read_surf_geom_locked(void *surfPtr, uint32_t *outW, uint32_t *outH, uint32_t *outBpr) {
    if (!surfPtr || !gProber.off.has_surf_geom) return false;
    KernelMetaReader rd {};
    const uint64_t sa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surfPtr));
    uint32_t w = 0u, h = 0u, bpr = 0u;
    if (!rd.rd32(sa + gProber.off.off_surf_w, &w) ||
        !rd.rd32(sa + gProber.off.off_surf_h, &h) ||
        !rd.rd32(sa + gProber.off.off_surf_bpr, &bpr)) {
        return false;
    }
    if (w == 0u || h == 0u || bpr < w) return false;
    if (outW) *outW = w;
    if (outH) *outH = h;
    if (outBpr) *outBpr = bpr;
    return true;
}

bool read_surf_id_locked(void *surfPtr, uint32_t *outId) {
    if (!surfPtr || !outId || !gProber.off.has_surf_id) return false;
    KernelMetaReader rd {};
    const uint64_t sa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surfPtr));
    return rd.rd32(sa + gProber.off.off_surf_id, outId) && (*outId != 0u);
}

// ---- Individual vhook handlers ---------------------------------------------

int handle_res_calc_vram(void *resSelf, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    if (!args || !ret || nargs != 2u || !kptr_aligned_ptr(resSelf)) return 0;
    if (!kptr_aligned(args[0]) || !kptr_aligned(args[1]) || args[0] == args[1]) return 0;
    if (!safe_kv_mapped(args[0], 8u) || !safe_kv_mapped(args[1], 8u)) return 0;
    if (!is_enabled() || !ensure_meta_cache()) return 0;

    ensure_locks();
    if (!gResRegLock) return 0;

    KernelMetaReader rd {};
    const uint64_t resAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resSelf));
    void *smPtr = nullptr, *mdPtr = nullptr, *vmPtr = nullptr, *surfPtr = nullptr;
    bool hasVerifiedGeom = false;
    uint32_t w = 0u, h = 0u, surfBpr = 0u;

    {
        ScopedLock lk(gResRegLock);
        (void)gProber.probe_resource(rd, resAddr, gMeta.resSize, gMeta.smSize, gMeta.vmSize,
                                     /*expectVidMem=*/false, /*expectDc=*/false);
        log_prober_transition(gProber);
        if (gProber.is_failed()) return 0;
        extract_res_ptrs_locked(resSelf, &smPtr, &mdPtr, &vmPtr, &surfPtr);
        if (!smPtr || !surfPtr) {
            // Non-IOSurface resource (e.g. DisplayPipe minimal resource): let legacy handler run.
            return 0;
        }
        hasVerifiedGeom = read_surf_geom_locked(surfPtr, &w, &h, &surfBpr);
    }

    // Tier 1 virtual getter: IOAccelMemory::getLength() (slot 36) outside gResRegLock.
    const uint64_t smLen = ioaccel_mem_get_length(smPtr);
    if (smLen == 0ull || smLen > kMaxIoAccelBoBytes) return 0;

    uint64_t allocSize = 0ull;
    uint32_t vramPitch = 0u;
    if (hasVerifiedGeom) {
        const LinearLayout lay = compute_linear_layout(w, h, surfBpr, 0u, smLen);
        if (!lay.ok) return 0;
        allocSize = lay.allocSize;
        vramPitch = lay.vramPitch;
    } else {
        // Bootstrap before 2nd distinct surface completes IOSurface geometry cross-check:
        // evaluate validated self-consistent macOS 26.x fields first so allocSize covers
        // align_up_256(bpr) * height even when args[1] has an unaligned bpr, falling back
        // to args[1] only when those fields aren't self-consistent.
        bool bootstrapped = false;
        if (gMeta.surfSize >= rdna4disp::kSurfBpr + 8u) {
            const uint64_t sa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surfPtr));
            uint32_t bw = 0u, bh = 0u, bb = 0u;
            if (rd.rd32(sa + rdna4disp::kSurfW, &bw) &&
                rd.rd32(sa + rdna4disp::kSurfH, &bh) &&
                rd.rd32(sa + rdna4disp::kSurfBpr, &bb) &&
                bw > 0u && bw <= kMaxSurfaceDim &&
                bh > 0u && bh <= kMaxSurfaceDim &&
                bb >= bw &&
                static_cast<uint64_t>(bb) * static_cast<uint64_t>(bh) <= smLen) {
                const LinearLayout lay = compute_linear_layout(bw, bh, bb, 0u, smLen);
                if (!lay.ok) return 0;
                allocSize = lay.allocSize;
                vramPitch = lay.vramPitch;
                w = bw;
                h = bh;
                surfBpr = bb;
                bootstrapped = true;
            }
        }
        if (!bootstrapped) {
            uint64_t inBpr = 0ull;
            memcpy(&inBpr, reinterpret_cast<const void *>(static_cast<uintptr_t>(args[1])), sizeof(inBpr));
            if (inBpr != 0ull && inBpr <= 0x10000000ull) {
                vramPitch = align_up_256(static_cast<uint32_t>(inBpr));
                allocSize = align_up_page(smLen);
            } else {
                return 0;
            }
        }
    }

    // Record pre-computed geometry in GarnetResRegistry so allocPhysical & initialize see it.
    {
        ScopedLock lk(gResRegLock);
        if (GarnetResEntry *e = alloc_or_find_res_locked(resSelf)) {
            e->sysmem_ptr = smPtr;
            e->md_ptr     = mdPtr;
            e->surf_ptr   = surfPtr;
            if (w != 0u) e->width = w;
            if (h != 0u) e->height = h;
            if (surfBpr != 0u) e->surf_bpr = surfBpr;
            e->vram_pitch = vramPitch;
        }
    }

    const uint64_t outAlloc = allocSize;
    const uint64_t outPitch = static_cast<uint64_t>(vramPitch);
    memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(args[0])), &outAlloc, sizeof(outAlloc));
    memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(args[1])), &outPitch, sizeof(outPitch));
    *ret = 0ull;
    return 1;
}

int handle_vidmem_alloc(void *vmSelf, uint64_t *ret) {
    if (!ret || !kptr_aligned_ptr(vmSelf)) return 0;
    if (!is_enabled() || !gCtx || !gCtx->dev || !gCtx->gmc.inited) return 0;

    ensure_locks();
    if (!gResRegLock) return 0;

    // Check if already allocated for this GarnetVidMemory.
    {
        ScopedLock lk(gResRegLock);
        if (GarnetVmEntry *ve = find_vm_locked(vmSelf)) {
            if (ve->bo != nullptr) {
                *ret = 1ull;
                return 1;
            }
        }
    }

    // Probe off_vm_res (unique IOAccelResource2* in GarnetVidMemory) and restrict
    // VRAM takeover strictly to IOSurface-backed resources BEFORE checking length so
    // DisplayPipe's non-IOSurface 0x40 dummy resource falls through cleanly (return 0)
    // to garnetmetal::vhook_handle -> *ret = 1ull.
    void *resSelf = nullptr;
    bool isIosurfaceRes = false;
    if (ensure_meta_cache()) {
        KernelMetaReader rd {};
        const uint64_t vmAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vmSelf));
        ScopedLock lk(gResRegLock);
        if (gProber.probe_vidmem(rd, vmAddr, gMeta.vmSize)) {
            uint64_t rPtr = 0ull;
            if (gProber.off.has_vm_res &&
                rd.rd64(vmAddr + gProber.off.off_vm_res, &rPtr) &&
                rd.is_resource2(rPtr)) {
                resSelf = reinterpret_cast<void *>(static_cast<uintptr_t>(rPtr));
            }
        }
        log_prober_transition(gProber);
        if (gProber.is_failed()) return 0;
        if (resSelf) {
            if (GarnetResEntry *re = find_res_locked(resSelf)) {
                if (re->surf_ptr != nullptr) isIosurfaceRes = true;
            }
            if (!isIosurfaceRes) {
                const uint64_t rAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resSelf));
                (void)gProber.probe_resource(rd, rAddr, gMeta.resSize, gMeta.smSize, gMeta.vmSize,
                                             /*expectVidMem=*/false, /*expectDc=*/false);
                log_prober_transition(gProber);
                if (gProber.is_failed()) return 0;
                void *surfPtr = nullptr;
                extract_res_ptrs_locked(resSelf, nullptr, nullptr, nullptr, &surfPtr);
                isIosurfaceRes = (surfPtr != nullptr);
            }
        }
    }
    if (!isIosurfaceRes) {
        return 0;
    }

    // Tier 1 virtual getter: IOAccelMemory::getLength() (slot 36).
    const uint64_t reqLen = ioaccel_mem_get_length(vmSelf);
    const uint64_t allocBytes = align_up_page(reqLen);
    if (allocBytes == 0ull || allocBytes > kMaxIoAccelBoBytes) {
        *ret = 0ull;
        return 1;
    }

    const bool fullBar = rdna4rebar::is_full_bar_aperture(
        gCtx->dev->bar0Size, gCtx->dev->vramLimit);
    const bool isScanout = false; // Non-scanout IOSurface BOs; WS _disp stays on rdna4scan.

    VRAMAllocation vramAlloc {};
    bool allocatedVis = false;
    {
        ScopedLock vp(gVramPoolLock);
        deferred_frees_drain_locked(gfx_seq_read(), kcq_seq_read());
        const uint64_t visFree = gCtx->gmc.vram_alloc.is_inited()
                                     ? gCtx->gmc.vram_alloc.bytes_free() : 0ull;
        const uint64_t hiFree  = gCtx->gmc.vram_alloc_hi.is_inited()
                                     ? gCtx->gmc.vram_alloc_hi.bytes_free() : 0ull;
        const VramPoolChoice choice = choose_vram_pool(fullBar, isScanout, visFree, hiFree, allocBytes);
        bool ok = false;
        if (choice == VramPoolChoice::kVisible && gCtx->gmc.vram_alloc.is_inited()) {
            ok = gCtx->gmc.vram_alloc.alloc(allocBytes, kVramPageSize, &vramAlloc);
            if (ok) {
                const uint64_t consoleMc   = gCtx->gmc.vram_start;
                const uint64_t consoleSize = rdna4rebar::kVisAllocOffset;
                const uint32_t consoleHi   = static_cast<uint32_t>(gCtx->gmc.vram_start >> 32);
                if (!visible_console_hi_ok(vramAlloc.gpu_va, vramAlloc.size,
                                           consoleMc, consoleSize, consoleHi)) {
                    gCtx->gmc.vram_alloc.free(vramAlloc);
                    vramAlloc = VRAMAllocation {};
                    ok = false;
                } else {
                    allocatedVis = true;
                }
            }
        } else if (choice == VramPoolChoice::kHigh && gCtx->gmc.vram_alloc_hi.is_inited()) {
            ok = gCtx->gmc.vram_alloc_hi.alloc(allocBytes, kVramPageSize, &vramAlloc);
            allocatedVis = false;
        }
        if (ok) telemetry_v2_sync_vram(gCtx);
    }

    if (vramAlloc.size == 0ull) {
        *ret = 0ull;
        return 1;
    }

    // Zero newly allocated VRAM once outside gVramPoolLock (prevents stale-VRAM disclosure).
    const IOReturn zrc = bo_zero_sdma_unlocked(vramAlloc.gpu_va, vramAlloc.size);
    if (zrc != kIOReturnSuccess) {
        ScopedLock vp(gVramPoolLock);
        if (allocatedVis) gCtx->gmc.vram_alloc.free(vramAlloc);
        else              gCtx->gmc.vram_alloc_hi.free(vramAlloc);
        telemetry_v2_sync_vram(gCtx);
        *ret = 0ull;
        return 1;
    }

    auto *bo = static_cast<GarnetSharedVramBo *>(IOMalloc(sizeof(GarnetSharedVramBo)));
    if (!bo) {
        ScopedLock vp(gVramPoolLock);
        if (allocatedVis) gCtx->gmc.vram_alloc.free(vramAlloc);
        else              gCtx->gmc.vram_alloc_hi.free(vramAlloc);
        telemetry_v2_sync_vram(gCtx);
        *ret = 0ull;
        return 1;
    }
    bzero(bo, sizeof(*bo));
    bo->refcnt = 1u; // Held by GarnetVidMemory entry in gVmTable.
    bo->vram   = vramAlloc;
    bo->gpu_mc = vramAlloc.gpu_va;
    bo->size   = vramAlloc.size;
    bo->vis    = allocatedVis;

    bool stored = false;
    {
        ScopedLock lk(gResRegLock);
        if (ensure_tables_locked()) {
            // Inherit geometry recorded in res62 if resSelf already registered.
            if (GarnetResEntry *re = find_res_locked(resSelf)) {
                bo->width      = re->width;
                bo->height     = re->height;
                bo->surf_bpr   = re->surf_bpr;
                bo->vram_pitch = re->vram_pitch;
            }
            for (uint32_t i = 0u; i < kVmTableCap; ++i) {
                if (!gVmTable[i].inUse) {
                    gVmTable[i].inUse   = true;
                    gVmTable[i].vm_self = vmSelf;
                    gVmTable[i].bo      = bo;
                    stored = true;
                    break;
                }
            }
        }
    }

    if (!stored) {
        release_bo_internal(bo, false);
        *ret = 0ull;
        return 1;
    }

    *ret = 1ull;
    return 1;
}

int handle_vidmem_dealloc_or_free(void *vmSelf, uint64_t *ret) {
    if (ret) *ret = 0ull;
    if (!vmSelf || !gResRegLock) return 0;

    GarnetSharedVramBo *dropBo = nullptr;
    {
        ScopedLock lk(gResRegLock);
        if (GarnetVmEntry *ve = find_vm_locked(vmSelf)) {
            dropBo = ve->bo;
            ve->inUse   = false;
            ve->vm_self = nullptr;
            ve->bo      = nullptr;
        }
    }
    if (dropBo) {
        release_bo_internal(dropBo, n1c_hung());
        return 1;
    }
    return 0;
}

int handle_vidmem_phys_seg(void *vmSelf, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    if (!args || !ret || nargs != 2u || !kptr_aligned_ptr(vmSelf) ||
        !kptr_aligned(args[1]) || !safe_kv_mapped(args[1], 8u)) {
        return 0;
    }
    if (!gCtx || !gCtx->dev || !gResRegLock) return 0;

    uint64_t gpuMc = 0ull, boSize = 0ull;
    bool boVis = false;
    bool found = false;
    {
        ScopedLock lk(gResRegLock);
        if (GarnetVmEntry *ve = find_vm_locked(vmSelf)) {
            if (ve->bo) {
                gpuMc  = ve->bo->gpu_mc;
                boSize = ve->bo->size;
                boVis  = ve->bo->vis;
                found  = true;
            }
        }
    }
    if (!found) return 0;

    uint64_t phys = 0ull, segLen = 0ull;
    const bool ok = compute_physical_segment(
        boVis, args[0], boSize,
        gCtx->gmc.vram_start, gCtx->dev->bar0Phys, gCtx->dev->bar0Size,
        gpuMc, &phys, &segLen);
    memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(args[1])), &segLen, sizeof(segLen));
    *ret = ok ? phys : 0ull;
    return 1;
}

int handle_res_initialize(void *resSelf, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    (void)args;
    (void)nargs;
    if (ret) *ret = 0ull;
    if (!is_enabled() || !kptr_aligned_ptr(resSelf) || !ensure_meta_cache()) return 0;

    ensure_locks();
    if (!gResRegLock) return 0;

    KernelMetaReader rd {};
    const uint64_t resAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resSelf));
    const task_t ownerTask = current_task();

    GarnetSharedVramBo *dropOld = nullptr;
    {
        ScopedLock lk(gResRegLock);
        (void)gProber.probe_resource(rd, resAddr, gMeta.resSize, gMeta.smSize, gMeta.vmSize,
                                     /*expectVidMem=*/false, /*expectDc=*/false);
        log_prober_transition(gProber);
        if (gProber.is_failed()) return 0;

        void *smPtr = nullptr, *mdPtr = nullptr, *vmPtr = nullptr, *surfPtr = nullptr;
        extract_res_ptrs_locked(resSelf, &smPtr, &mdPtr, &vmPtr, &surfPtr);

        GarnetSharedVramBo *bo = nullptr;
        if (vmPtr) {
            if (GarnetVmEntry *ve = find_vm_locked(vmPtr)) {
                bo = ve->bo;
            }
        }
        // Cross-process IOSurface reuse: if another GarnetResource already bound the same
        // IOSurface* to a GarnetSharedVramBo, alias that BO cleanly.
        if (!bo && surfPtr && gResTable) {
            for (uint32_t i = 0u; i < kResTableCap; ++i) {
                if (gResTable[i].inUse && gResTable[i].surf_ptr == surfPtr && gResTable[i].bo) {
                    bo = gResTable[i].bo;
                    break;
                }
            }
        }
        if (!bo) return 0;

        GarnetResEntry *e = alloc_or_find_res_locked(resSelf);
        if (!e) return 0;
        if (e->bo != bo) {
            dropOld = e->bo;
            retain_bo(bo);
            e->bo = bo;
        }
        e->vm_self    = vmPtr;
        e->sysmem_ptr = smPtr;
        e->md_ptr     = mdPtr;
        e->surf_ptr   = surfPtr;
        e->owner_task = ownerTask;

        uint32_t w = 0u, h = 0u, bpr = 0u, sid = 0u;
        if (read_surf_geom_locked(surfPtr, &w, &h, &bpr)) {
            e->width = w;
            e->height = h;
            e->surf_bpr = bpr;
            if (bo->width == 0u) {
                bo->width = w;
                bo->height = h;
                bo->surf_bpr = bpr;
            }
        }
        if (read_surf_id_locked(surfPtr, &sid)) {
            e->iosurface_id = sid;
            if (bo->iosurface_id == 0u) bo->iosurface_id = sid;
        }
    }

    if (dropOld) release_bo_internal(dropOld, n1c_hung());
    return 1;
}

int handle_res_free(void *resSelf, uint64_t *ret) {
    if (ret) *ret = 0ull;
    if (!resSelf || !gResRegLock) return 0;

    GarnetSharedVramBo *dropBo = nullptr;
    {
        ScopedLock lk(gResRegLock);
        if (GarnetResEntry *e = find_res_locked(resSelf)) {
            dropBo = e->bo;
            bzero(e, sizeof(*e));
        }
    }
    if (dropBo) {
        release_bo_internal(dropBo, n1c_hung());
        return 1;
    }
    return 0;
}

int handle_res_prepare_complete(void *resSelf, bool isPrepare, uint64_t *ret) {
    if (ret) *ret = 0ull;
    if (!resSelf || !gResRegLock) return 0;

    ScopedLock lk(gResRegLock);
    GarnetResEntry *e = find_res_locked(resSelf);
    if (!e) return 0;
    if (isPrepare) {
        ++e->prepare_depth;
    } else if (e->prepare_depth > 0u) {
        --e->prepare_depth;
    }
    return 1;
}

int handle_res_pageon(void *resSelf, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    (void)args;
    (void)nargs;
    if (!ret || !resSelf || !gResRegLock || !is_enabled()) return 0;

    PagingSnap sn {};
    {
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_res_locked(resSelf);
        if (!e || !e->bo) return 0;
        retain_bo(e->bo);
        sn.bo         = e->bo;
        sn.retain_md_locked(e->md_ptr);
        sn.gpu_mc     = e->bo->gpu_mc;
        sn.size       = e->bo->size;
        sn.vram_pitch = e->bo->vram_pitch ? e->bo->vram_pitch : e->vram_pitch;
        sn.surf_bpr   = e->bo->surf_bpr ? e->bo->surf_bpr : e->surf_bpr;
        sn.height     = e->bo->height ? e->bo->height : e->height;
        sn.vis        = e->bo->vis;
        sn.vram_valid = e->bo->vram_valid;
        sn.last_seed  = e->bo->last_synced_seed;
    }

    IOReturn kr = kIOReturnSuccess;
    if (!sn.vram_valid) {
        bool didTransfer = false;
        kr = execute_paging_unlocked(sn, /*vramToSys=*/false, &didTransfer);
        if (kr == kIOReturnSuccess) {
            ScopedLock lk(gResRegLock);
            sn.bo->vram_valid = true;
        }
    }
    sn.release_md();
    release_bo_internal(sn.bo, n1c_hung());
    *ret = static_cast<uint64_t>(static_cast<uint32_t>(kr));
    return 1;
}

int handle_res_pageoff(void *resSelf, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    if (!ret || !resSelf || !gResRegLock || !is_enabled()) return 0;

    bool *outAsyncPending = nullptr;
    if (args && nargs >= 3u && safe_kv_mapped(args[2], 1u)) {
        outAsyncPending = reinterpret_cast<bool *>(static_cast<uintptr_t>(args[2]));
    }

    PagingSnap sn {};
    {
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_res_locked(resSelf);
        if (!e || !e->bo) return 0;
        retain_bo(e->bo);
        sn.bo         = e->bo;
        sn.retain_md_locked(e->md_ptr);
        sn.gpu_mc     = e->bo->gpu_mc;
        sn.size       = e->bo->size;
        sn.vram_pitch = e->bo->vram_pitch ? e->bo->vram_pitch : e->vram_pitch;
        sn.surf_bpr   = e->bo->surf_bpr ? e->bo->surf_bpr : e->surf_bpr;
        sn.height     = e->bo->height ? e->bo->height : e->height;
        sn.vis        = e->bo->vis;
        sn.gpu_dirty  = e->bo->gpu_dirty;
        sn.write_gen  = e->bo->write_gen;
        sn.prod_sess  = e->bo->producer_session_token;
        sn.prod_synch = e->bo->producer_syncobj_h;
        sn.prod_val   = e->bo->producer_fence_value;
        sn.prod_gfx   = e->bo->producer_gfx_seq;
        sn.prod_kcq   = e->bo->producer_kcq_seq;
    }

    IOReturn kr = kIOReturnSuccess;
    if (sn.gpu_dirty) {
        // Bounded 2000 ms producer wait strictly OUTSIDE gResRegLock and Ranks 0..4.
        wait_producer_bounded(sn);
        bool didTransfer = false;
        kr = execute_paging_unlocked(sn, /*vramToSys=*/true, &didTransfer);
        if (kr == kIOReturnSuccess) {
            ScopedLock lk(gResRegLock);
            if (sn.bo->write_gen == sn.write_gen) {
                sn.bo->gpu_dirty = false;
            }
        }
    }

    // Synchronous completion: clear *outAsyncPending so IOAccelResource2::pageoffIfNeeded
    // does not wait on an un-signaled IOAccelEvent stamp.
    if (outAsyncPending) *outAsyncPending = false;
    sn.release_md();
    release_bo_internal(sn.bo, n1c_hung());
    *ret = static_cast<uint64_t>(static_cast<uint32_t>(kr));
    return 1;
}

// Zero-trust lookup of caller's own GarnetResEntry matching task + iosurface_id + resource_id.
GarnetResEntry *find_owned_res_locked(task_t callerTask, uint32_t iosurfId, uint32_t resId,
                                      uint32_t width, uint32_t height, uint32_t bpr,
                                      bool *outPermDenied) {
    if (outPermDenied) *outPermDenied = false;
    if (!gResTable || !callerTask || iosurfId == 0u || resId == 0u) return nullptr;

    GarnetResEntry *exactMatch = nullptr;
    GarnetResEntry *unboundMatch = nullptr;
    bool seenOtherTask = false;

    for (uint32_t i = 0u; i < kResTableCap; ++i) {
        GarnetResEntry &e = gResTable[i];
        if (!e.inUse || !e.bo) continue;

        if (e.owner_task != callerTask) {
            if ((e.iosurface_id != 0u && e.iosurface_id == iosurfId) ||
                (e.bo->iosurface_id != 0u && e.bo->iosurface_id == iosurfId)) {
                seenOtherTask = true;
            }
            continue;
        }

        // Exact match on already-bound (resource_id, iosurface_id).
        if (e.resource_id == resId && e.iosurface_id == iosurfId) {
            exactMatch = &e;
            break;
        }
        if (e.resource_id != 0u && e.resource_id != resId) continue;

        // If IOSurfaceID offset is verified, require exact live IOSurface ID match.
        uint32_t liveId = 0u;
        if (read_surf_id_locked(e.surf_ptr, &liveId)) {
            if (liveId != iosurfId) continue;
        } else if (e.iosurface_id != 0u && e.iosurface_id != iosurfId) {
            continue;
        } else if (e.bo->iosurface_id != 0u && e.bo->iosurface_id != iosurfId) {
            continue;
        }

        // Optional geometry consistency check when dimensions are supplied.
        if (width != 0u && e.width != 0u && e.width != width) continue;
        if (height != 0u && e.height != 0u && e.height != height) continue;
        if (bpr != 0u && e.surf_bpr != 0u && e.surf_bpr != bpr) continue;

        if (!unboundMatch) unboundMatch = &e;
    }

    if (exactMatch) return exactMatch;
    if (unboundMatch) return unboundMatch;
    if (seenOtherTask && outPermDenied) *outPermDenied = true;
    return nullptr;
}

} // namespace

bool is_enabled() {
    if (!boot_enabled() || n1c_hung()) return false;
    return gProber.is_usable();
}

bool is_prober_valid() {
    return gProber.is_valid();
}

void shutdown() {
    if (!gResRegLock) return;
    GarnetSharedVramBo *dropList[64] {};
    uint32_t dropN = 0u;

    auto flushDrops = [&]() {
        for (uint32_t i = 0u; i < dropN; ++i) {
            release_bo_internal(dropList[i], true);
            dropList[i] = nullptr;
        }
        dropN = 0u;
    };

    for (;;) {
        {
            ScopedLock lk(gResRegLock);
            if (gResTable) {
                for (uint32_t i = 0u; i < kResTableCap && dropN < 64u; ++i) {
                    if (gResTable[i].inUse) {
                        if (gResTable[i].bo) dropList[dropN++] = gResTable[i].bo;
                        bzero(&gResTable[i], sizeof(GarnetResEntry));
                    }
                }
            }
            if (gVmTable) {
                for (uint32_t i = 0u; i < kVmTableCap && dropN < 64u; ++i) {
                    if (gVmTable[i].inUse) {
                        if (gVmTable[i].bo) dropList[dropN++] = gVmTable[i].bo;
                        bzero(&gVmTable[i], sizeof(GarnetVmEntry));
                    }
                }
            }
        }
        if (dropN == 0u) break;
        flushDrops();
    }
}

int handle_mm_hook(uint32_t op, void *obj) {
    if (!is_enabled()) return static_cast<int>(kIOReturnUnsupported);
    if (!kptr_aligned_ptr(obj) || op > GARNET_MM_FREE) {
        return static_cast<int>(kIOReturnBadArgument);
    }
    // Validate and succeed cleanly without touching RADV's 48-bit Session page tables.
    return static_cast<int>(kIOReturnSuccess);
}

int handle_vhook(uint32_t cls, uint32_t slot, void *self,
                 const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    if (cls == GARNET_VC_RESOURCE) {
        switch (slot) {
        case 18u: return handle_res_free(self, ret);
        case 40u: return handle_res_initialize(self, args, nargs, ret);
        case 46u: return handle_res_prepare_complete(self, true, ret);
        case 47u: return handle_res_prepare_complete(self, false, ret);
        case 55u: return handle_res_pageon(self, args, nargs, ret);
        case 57u: return handle_res_pageoff(self, args, nargs, ret);
        case 62u: return handle_res_calc_vram(self, args, nargs, ret);
        default:  return 0;
        }
    }
    if (cls == GARNET_VC_VIDMEMORY) {
        switch (slot) {
        case 18u: return handle_vidmem_dealloc_or_free(self, ret);
        case 43u: return handle_vidmem_phys_seg(self, args, nargs, ret);
        case 61u: return handle_vidmem_alloc(self, ret);
        case 62u: return handle_vidmem_dealloc_or_free(self, ret);
        default:  return 0;
        }
    }
    return 0;
}

IOReturn handle_import(const N1cRef &ref, task_t callerTask,
                       const rdna4n_ioaccel_res_import_in *in,
                       rdna4n_ioaccel_res_import_out *out) {
    if (!in || !out) return kIOReturnBadArgument;
    bzero(out, sizeof(*out));
    if (in->reserved != 0u || in->iosurface_id == 0u || in->ioaccel_resource_id == 0u ||
        in->width == 0u || in->height == 0u || in->bpr < in->width) {
        out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }
    if (!is_enabled()) {
        out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
        return kIOReturnUnsupported;
    }

    ScopedPmAccess pm;
    if (!pm.entered) {
        out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
        return pm.status;
    }
    ensure_locks();
    if (!gResRegLock) {
        out->status = RDNA4N_IOACCEL_RES_ERR_NO_MEM;
        return kIOReturnNoMemory;
    }

    const LinearLayout wantLay = compute_linear_layout(in->width, in->height, in->bpr, 0u, 0ull);
    if (!wantLay.ok) {
        out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }

    PagingSnap sn {};
    bool needPageon = false;
    bool permDenied = false;
    {
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_owned_res_locked(
            callerTask, in->iosurface_id, in->ioaccel_resource_id,
            in->width, in->height, in->bpr, &permDenied);
        if (!e || !e->bo) {
            out->status = permDenied ? RDNA4N_IOACCEL_RES_ERR_NOT_PERM
                                     : RDNA4N_IOACCEL_RES_ERR_NOT_FOUND;
            return permDenied ? kIOReturnNotPrivileged : kIOReturnNotFound;
        }

        // Feed authoritative userspace (width, height, bpr, iosurface_id) into 2-surface prober.
        if (e->surf_ptr && ensure_meta_cache()) {
            KernelMetaReader rd {};
            const uint64_t sa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(e->surf_ptr));
            (void)gProber.probe_iosurface_geom(rd, sa, gMeta.surfSize, in->width, in->height, in->bpr);
            (void)gProber.probe_iosurface_id(rd, sa, gMeta.surfSize, in->iosurface_id);
            log_prober_transition(gProber);
            if (gProber.is_failed()) {
                out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
                return kIOReturnUnsupported;
            }
        }

        GarnetSharedVramBo *bo = e->bo;
        if (wantLay.allocSize > bo->size) {
            out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
            return kIOReturnBadArgument;
        }

        e->resource_id  = in->ioaccel_resource_id;
        e->iosurface_id = in->iosurface_id;
        e->width        = in->width;
        e->height       = in->height;
        e->surf_bpr     = in->bpr;
        e->vram_pitch   = wantLay.vramPitch;

        bo->iosurface_id = in->iosurface_id;
        bo->width        = in->width;
        bo->height       = in->height;
        bo->surf_bpr     = in->bpr;
        bo->vram_pitch   = wantLay.vramPitch;

        retain_bo(bo); // Retained across pageon + transferred to Session BO handle on success.
        sn.bo         = bo;
        sn.retain_md_locked(e->md_ptr);
        sn.gpu_mc     = bo->gpu_mc;
        sn.size       = bo->size;
        sn.vram_pitch = bo->vram_pitch;
        sn.surf_bpr   = bo->surf_bpr;
        sn.height     = bo->height;
        sn.vis        = bo->vis;
        sn.vram_valid = bo->vram_valid;
        sn.last_seed  = bo->last_synced_seed;

        const bool expectCpu = (in->flags & RDNA4N_IOACCEL_IMPORT_F_EXPECT_CPU_CONTENTS) != 0u;
        needPageon = expectCpu && (!bo->vram_valid || in->cur_seed != bo->last_synced_seed);
    }

    // Run on-demand SDMA pageon strictly OUTSIDE gResRegLock and Session::lock.
    if (needPageon) {
        bool didTransfer = false;
        const IOReturn pkr = execute_paging_unlocked(sn, /*vramToSys=*/false, &didTransfer);
        sn.release_md();
        if (pkr != kIOReturnSuccess) {
            release_bo_internal(sn.bo, n1c_hung());
            out->status = RDNA4N_IOACCEL_RES_ERR_SDMA;
            return pkr;
        }
        ScopedLock lk(gResRegLock);
        sn.bo->last_synced_seed = in->cur_seed;
        sn.bo->vram_valid = true;
    } else {
        sn.release_md();
    }

    // Install standard refcounted Session BO alias slot (1..RDNA4N_MAX_BOS-1).
    Session *s = session_acquire(ref);
    if (!s) {
        release_bo_internal(sn.bo, n1c_hung());
        out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
        return kIOReturnNotOpen;
    }
    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess) {
        IOLockUnlock(s->lock);
        release_bo_internal(sn.bo, n1c_hung());
        out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
        return gateRc;
    }

    const uint32_t handle = session_alloc_bo_handle(s);
    if (handle == 0u) {
        IOLockUnlock(s->lock);
        release_bo_internal(sn.bo, n1c_hung());
        out->status = RDNA4N_IOACCEL_RES_ERR_NO_MEM;
        return kIOReturnNoMemory;
    }

    Bo &b = s->bo[handle];
    b = Bo {};
    b.kind         = sn.vis ? kBoVis : kBoHi;
    b.mc           = sn.gpu_mc;
    b.size         = sn.size;
    b.flags        = RDNA4N_GEM_VRAM_CLEARED | RDNA4N_GEM_VM_ALWAYS_VALID;
    b.sharedVramBo = sn.bo; // Ownership of +1 ref transfers to Session BO slot.
    IOLockUnlock(s->lock);

    {
        ScopedLock lk(gResRegLock);
        out->bo_handle          = handle;
        out->vram_pitch         = sn.bo->vram_pitch;
        out->bo_size            = sn.bo->size;
        out->fence_export_token = sn.bo->producer_fence_token;
        out->fence_value        = sn.bo->producer_fence_value;
        out->synced_seed        = sn.bo->last_synced_seed;
        out->status             = RDNA4N_IOACCEL_RES_OK;
    }
    return kIOReturnSuccess;
}

IOReturn handle_sync_state(const N1cRef &ref, task_t callerTask,
                           const rdna4n_ioaccel_res_sync_in *in,
                           rdna4n_ioaccel_res_sync_out *out) {
    if (!in || !out) return kIOReturnBadArgument;
    bzero(out, sizeof(*out));
    if (in->iosurface_id == 0u || in->ioaccel_resource_id == 0u) {
        out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }
    if (in->op != RDNA4N_IOACCEL_SYNC_OP_PUBLISH_WRITE &&
        in->op != RDNA4N_IOACCEL_SYNC_OP_SYNC_SEED) {
        out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }
    const bool hasSyncobj = (in->flags & RDNA4N_IOACCEL_SYNC_F_HAS_SYNCOBJ) != 0u;
    const bool hasToken   = (in->flags & RDNA4N_IOACCEL_SYNC_F_HAS_TOKEN) != 0u;
    if ((hasSyncobj && hasToken) || (in->flags & ~(RDNA4N_IOACCEL_SYNC_F_HAS_SYNCOBJ | RDNA4N_IOACCEL_SYNC_F_HAS_TOKEN)) != 0u) {
        out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }
    if (!is_enabled()) {
        out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
        return kIOReturnUnsupported;
    }

    ScopedPmAccess pm;
    if (!pm.entered) {
        out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
        return pm.status;
    }
    ensure_locks();
    if (!gResRegLock) {
        out->status = RDNA4N_IOACCEL_RES_ERR_NO_MEM;
        return kIOReturnNoMemory;
    }

    if (in->op == RDNA4N_IOACCEL_SYNC_OP_PUBLISH_WRITE) {
        uint64_t resolvedToken = 0ull;
        const uint64_t sessTok = make_session_token(ref);
        if (hasSyncobj) {
            if (in->syncobj_handle == 0u || !gTimelineMgr.isReady()) {
                out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
                return kIOReturnBadArgument;
            }
            const kern_return_t fkr = gTimelineMgr.resolveFenceToken(
                sessTok, in->syncobj_handle, &resolvedToken);
            if (fkr != kIOReturnSuccess || resolvedToken == 0ull) {
                out->status = RDNA4N_IOACCEL_RES_ERR_NOT_FOUND;
                return (fkr != kIOReturnSuccess) ? fkr : kIOReturnNotFound;
            }
        } else if (hasToken) {
            resolvedToken = in->fence_export_token;
        }

        const uint64_t curGfx = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        const uint64_t curKcq = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);

        bool permDenied = false;
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_owned_res_locked(
            callerTask, in->iosurface_id, in->ioaccel_resource_id, 0u, 0u, 0u, &permDenied);
        if (!e || !e->bo) {
            out->status = permDenied ? RDNA4N_IOACCEL_RES_ERR_NOT_PERM
                                     : RDNA4N_IOACCEL_RES_ERR_NOT_FOUND;
            return permDenied ? kIOReturnNotPrivileged : kIOReturnNotFound;
        }
        GarnetSharedVramBo *bo = e->bo;
        bo->gpu_dirty              = true;
        bo->vram_valid             = true;
        bo->last_synced_seed       = in->cur_seed;
        bo->write_gen             += 1ull;
        bo->producer_fence_token   = resolvedToken;
        bo->producer_fence_value   = (hasSyncobj || hasToken) ? in->fence_value : 0ull;
        bo->producer_session_token = hasSyncobj ? sessTok : 0ull;
        bo->producer_syncobj_h     = hasSyncobj ? in->syncobj_handle : 0u;
        bo->producer_gfx_seq       = curGfx;
        bo->producer_kcq_seq       = curKcq;

        out->fence_export_token = bo->producer_fence_token;
        out->fence_value        = bo->producer_fence_value;
        out->synced_seed        = bo->last_synced_seed;
        out->flags              = RDNA4N_IOACCEL_SYNC_F_GPU_DIRTY | RDNA4N_IOACCEL_SYNC_F_VRAM_VALID;
        out->status             = RDNA4N_IOACCEL_RES_OK;
        return kIOReturnSuccess;
    }

    // RDNA4N_IOACCEL_SYNC_OP_SYNC_SEED
    PagingSnap sn {};
    bool needPageon = false;
    bool permDenied = false;
    {
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_owned_res_locked(
            callerTask, in->iosurface_id, in->ioaccel_resource_id, 0u, 0u, 0u, &permDenied);
        if (!e || !e->bo) {
            out->status = permDenied ? RDNA4N_IOACCEL_RES_ERR_NOT_PERM
                                     : RDNA4N_IOACCEL_RES_ERR_NOT_FOUND;
            return permDenied ? kIOReturnNotPrivileged : kIOReturnNotFound;
        }
        GarnetSharedVramBo *bo = e->bo;
        retain_bo(bo);
        sn.bo         = bo;
        sn.retain_md_locked(e->md_ptr);
        sn.gpu_mc     = bo->gpu_mc;
        sn.size       = bo->size;
        sn.vram_pitch = bo->vram_pitch ? bo->vram_pitch : e->vram_pitch;
        sn.surf_bpr   = bo->surf_bpr ? bo->surf_bpr : e->surf_bpr;
        sn.height     = bo->height ? bo->height : e->height;
        sn.vis        = bo->vis;
        sn.vram_valid = bo->vram_valid;
        sn.last_seed  = bo->last_synced_seed;

        needPageon = (!bo->vram_valid || in->cur_seed != bo->last_synced_seed);
    }

    bool didPageon = false;
    if (needPageon) {
        const IOReturn pkr = execute_paging_unlocked(sn, /*vramToSys=*/false, &didPageon);
        sn.release_md();
        if (pkr != kIOReturnSuccess) {
            release_bo_internal(sn.bo, n1c_hung());
            out->status = RDNA4N_IOACCEL_RES_ERR_SDMA;
            return pkr;
        }
        ScopedLock lk(gResRegLock);
        sn.bo->last_synced_seed = in->cur_seed;
        sn.bo->vram_valid = true;
    } else {
        sn.release_md();
    }

    {
        ScopedLock lk(gResRegLock);
        out->fence_export_token = sn.bo->producer_fence_token;
        out->fence_value        = sn.bo->producer_fence_value;
        out->synced_seed        = sn.bo->last_synced_seed;
        out->flags              = (didPageon ? RDNA4N_IOACCEL_SYNC_F_PAGEON_DONE : 0u) |
                                  (sn.bo->gpu_dirty ? RDNA4N_IOACCEL_SYNC_F_GPU_DIRTY : 0u) |
                                  (sn.bo->vram_valid ? RDNA4N_IOACCEL_SYNC_F_VRAM_VALID : 0u);
        out->status             = RDNA4N_IOACCEL_RES_OK;
    }
    release_bo_internal(sn.bo, n1c_hung());
    return kIOReturnSuccess;
}

void release_shared_bo(void *sharedBoPtr, bool leak) {
    release_bo_internal(static_cast<GarnetSharedVramBo *>(sharedBoPtr), leak);
}

bool s3_collect_vram_ranges(S3PushRangeFn fn, void *ctx) {
    if (!fn || !gResRegLock || !gVmTable) return true;
    // Snapshot unique live BOs under gResRegLock, then push outside the leaf lock.
    struct RangeSnap {
        uint64_t mc;
        uint64_t size;
        bool     hi;
    };
    auto *snaps = static_cast<RangeSnap *>(IOMalloc(sizeof(RangeSnap) * kVmTableCap));
    if (!snaps) return false;
    uint32_t count = 0u;

    {
        ScopedLock lk(gResRegLock);
        for (uint32_t i = 0u; i < kVmTableCap; ++i) {
            if (!gVmTable[i].inUse || !gVmTable[i].bo) continue;
            const GarnetSharedVramBo *bo = gVmTable[i].bo;
            if (bo->size == 0ull) continue;
            bool dup = false;
            for (uint32_t j = 0u; j < count; ++j) {
                if (snaps[j].mc == bo->gpu_mc) { dup = true; break; }
            }
            if (!dup) {
                snaps[count++] = RangeSnap{ bo->gpu_mc, bo->size, !bo->vis };
            }
        }
    }

    bool ok = true;
    for (uint32_t i = 0u; i < count; ++i) {
        if (!fn(ctx, snaps[i].mc, snaps[i].size, snaps[i].hi)) {
            ok = false;
            break;
        }
    }
    IOFree(snaps, sizeof(RangeSnap) * kVmTableCap);
    return ok;
}

} // namespace ioaccel_res
} // namespace amdgpu
