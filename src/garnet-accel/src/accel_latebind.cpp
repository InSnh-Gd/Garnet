//
//  accel_latebind.cpp — Opt-in BootKC deferred IOAcceleratorFamily2 + IOFramebuffer
//  runtime late-binding for GarnetAccel.kext (GARNET_BOOTKC_LATEBIND=1).
//
//  No static links to com.apple.iokit.IOAcceleratorFamily2 or
//  com.apple.iokit.IOGraphicsFamily. Fail-closed on any slide, UUID, class size,
//  vtable terminator, prologue, or 14-class gate_compare() mismatch.
//
#ifndef GARNET_BOOTKC_LATEBIND
#define GARNET_BOOTKC_LATEBIND 0
#endif

#if GARNET_BOOTKC_LATEBIND

#include "accel_latebind.hpp"
#include "accel_latebind_pure.h"
#include "garnetaccel_pure.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSOrderedSet.h>
#include <libkern/c++/OSSymbol.h>
#include <IOKit/IOCatalogue.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/vnode.h>

extern "C" {
extern kmod_info_t kmod_info;
void *garnetaccel_osobject_new(size_t size) __asm__("__ZN8OSObjectnwEm");
void  garnetaccel_osobject_delete(void *ptr, size_t size) __asm__("__ZN8OSObjectdlEPvm");
}

#ifndef FREAD
#define FREAD 0x0001
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0x0100
#endif
#ifndef VNODE_LOOKUP_NOFOLLOW
#define VNODE_LOOKUP_NOFOLLOW 0x01
#endif

namespace garnetaccel_latebind {

namespace {

using ParentC2Fn = void (*)(void *self, const OSMetaClass *meta);
using ParentD2Fn = void (*)(void *self);

constexpr size_t kHdrReadCap = 256u * 1024u;
constexpr size_t kSubHdrReadLen = 16384u;

class AccelLateMetaClass final : public OSMetaClass {
public:
    using AllocFn = OSObject *(*)(const OSMetaClass *meta, uint32_t classIdx);

    static void *operator new(size_t, void *p) noexcept { return p; }
    using OSMetaClass::operator delete;

    AccelLateMetaClass(const char *name, const OSMetaClass *superMeta,
                       unsigned int size, uint32_t classIdx, AllocFn allocFn)
        : OSMetaClass(name, superMeta, size), fClassIdx(classIdx), fAlloc(allocFn) {}

    OSObject *alloc() const override {
        return fAlloc ? fAlloc(this, fClassIdx) : nullptr;
    }

private:
    uint32_t fClassIdx;
    AllocFn  fAlloc;
};

const OSMetaClass *lookup_metaclass(const char *name) {
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(name);
    if (!sym) return nullptr;
    const OSMetaClass *mc = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return mc;
}

bool read_exact_vnode(vnode_t vp, vfs_context_t ctx, off_t offset, void *buf, size_t len) {
    uint8_t *dst = static_cast<uint8_t *>(buf);
    size_t done = 0u;
    while (done < len) {
        const size_t chunk = (len - done > 0x100000u) ? 0x100000u : (len - done);
        int resid = 0;
        const int err = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(dst + done),
                                static_cast<int>(chunk), offset + static_cast<off_t>(done),
                                UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid,
                                vfs_context_proc(ctx));
        if (err != 0) return false;
        const size_t got = chunk - static_cast<size_t>(resid);
        if (got == 0u) return false;
        done += got;
    }
    return true;
}

struct LateClassSlot {
    const OSMetaClass *parentMeta { nullptr };
    const uintptr_t   *parentVt   { nullptr };
    ParentC2Fn         parentC2   { nullptr };
    ParentD2Fn         parentD2   { nullptr };
    uint32_t           parentSize { 0u };
    uint32_t           nSlots     { 0u };
    uintptr_t          leafVt[kMaxClassSlots + kVtableHeaderPtrs + 1u] {};
    alignas(AccelLateMetaClass) uint8_t metaBuf[sizeof(AccelLateMetaClass)] {};
    AccelLateMetaClass *leafMeta  { nullptr };
};

struct AccelLateBindRuntime {
    IOLock              *lock          { nullptr };
    bool                 armed         { false };
    uint32_t             workerRunning { 0u };
    uint32_t             stopping      { 0u };
    int                  wakeEvent     { 0 };
    int                  doneEvent     { 0 };
    AccelLateBindVerdict verdict       { AccelLateBindVerdict::kDisabled };
    uint32_t             totalSlots    { 0u };
    LateClassSlot        classes[kAccelClassCount] {};
};

AccelLateBindRuntime gLate {};

uint64_t accel_lb_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

uint32_t accel_lb_elapsed_ms(uint64_t startNs) {
    const uint64_t cur = accel_lb_now_ns();
    return (cur >= startNs) ? static_cast<uint32_t>((cur - startNs) / 1000000ull) : 0u;
}

void ensure_accel_lb_lock() {
    if (gLate.lock) return;
    IOLock *l = IOLockAlloc();
    if (l && !OSCompareAndSwapPtr(nullptr, l, &gLate.lock)) IOLockFree(l);
}

bool all_parent_metaclasses_resident() {
    for (uint32_t i = 0u; i < kAccelClassCount; ++i) {
        if (!lookup_metaclass(kAccel15ClassSpecs[i].parentName)) return false;
    }
    return true;
}

bool aux_killswitch_allows() {
    uint32_t v = 0u;
    const bool present = PE_parse_boot_argn("garnet-aux", &v, sizeof(v));
    return garnetaccel::aux_enabled(present, v);
}

bool bootkc_optin_allows() {
    uint32_t v = 0u;
    const bool present = PE_parse_boot_argn("garnet-bootkc", &v, sizeof(v));
    return bootkc_accel_enabled(true, aux_killswitch_allows(), present, v);
}

bool read_subimage_symtab(vnode_t vp, vfs_context_t ctx, uint64_t fileSize,
                          const FilesetEntrySlice &slice, SubimageMeta &metaOut,
                          uint8_t *&nlistOut, size_t &nlistBytesOut,
                          uint8_t *&strOut, size_t &strBytesOut) {
    nlistOut = nullptr;
    strOut = nullptr;
    nlistBytesOut = 0u;
    strBytesOut = 0u;

    uint8_t *subBuf = static_cast<uint8_t *>(IOMalloc(kSubHdrReadLen));
    if (!subBuf) return false;
    const size_t hdrLen = (fileSize - slice.fileoff < kSubHdrReadLen)
        ? static_cast<size_t>(fileSize - slice.fileoff) : kSubHdrReadLen;
    const bool hdrOk = read_exact_vnode(vp, ctx, static_cast<off_t>(slice.fileoff), subBuf, hdrLen) &&
                       parse_subimage_meta(subBuf, hdrLen, fileSize, true, metaOut);
    IOFree(subBuf, kSubHdrReadLen);
    if (!hdrOk) return false;

    const size_t nlBytes = static_cast<size_t>(metaOut.nsyms) * 16u;
    const size_t stBytes = static_cast<size_t>(metaOut.strsize);
    uint8_t *nl = static_cast<uint8_t *>(IOMalloc(nlBytes));
    uint8_t *st = static_cast<uint8_t *>(IOMalloc(stBytes));
    if (!nl || !st ||
        !read_exact_vnode(vp, ctx, static_cast<off_t>(metaOut.symoff), nl, nlBytes) ||
        !read_exact_vnode(vp, ctx, static_cast<off_t>(metaOut.stroff), st, stBytes)) {
        if (nl) IOFree(nl, nlBytes);
        if (st) IOFree(st, stBytes);
        return false;
    }
    nlistOut = nl;
    nlistBytesOut = nlBytes;
    strOut = st;
    strBytesOut = stBytes;
    return true;
}

AccelLateBindVerdict try_latebind_bootkc_once(bool requestDemandLoad) {
    if (requestDemandLoad) {
        if (!lookup_metaclass("IOFramebuffer")) {
            (void)OSKextLoadKextWithIdentifier(kIOGraphicsBundleID);
        }
        if (!lookup_metaclass("IOGraphicsAccelerator2")) {
            (void)OSKextLoadKextWithIdentifier(kIOAccel2BundleID);
        }
    }

    // Every one of the 15 parent OSMetaClass singletons must be resident.
    for (uint32_t i = 0u; i < kAccelClassCount; ++i) {
        const OSMetaClass *mc = lookup_metaclass(kAccel15ClassSpecs[i].parentName);
        if (!mc) {
            return AccelLateBindVerdict::kSymbolResolutionFailed;
        }
        gLate.classes[i].parentMeta = mc;
    }

    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = nullptr;
    if (!ctx || vnode_open(kSysKCPath, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0 || !vp) {
        return AccelLateBindVerdict::kSysKcIoFailed;
    }

    struct vnode_attr va {};
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) != 0 || !VATTR_IS_SUPPORTED(&va, va_data_size)) {
        vnode_close(vp, FREAD, ctx);
        return AccelLateBindVerdict::kSysKcIoFailed;
    }
    const uint64_t fileSize = static_cast<uint64_t>(va.va_data_size);
    if (fileSize < 64ULL || fileSize > kMaxSysKCFileBytes) {
        vnode_close(vp, FREAD, ctx);
        return AccelLateBindVerdict::kSysKcIoFailed;
    }

    const size_t topReadLen = (fileSize < kHdrReadCap) ? static_cast<size_t>(fileSize) : kHdrReadCap;
    uint8_t *topBuf = static_cast<uint8_t *>(IOMalloc(topReadLen));
    FilesetEntrySlice accSlice {};
    FilesetEntrySlice gfxSlice {};
    const bool fsOk = topBuf &&
                      read_exact_vnode(vp, ctx, 0, topBuf, topReadLen) &&
                      parse_fileset_entry(topBuf, topReadLen, fileSize, kIOAccel2BundleID, accSlice) &&
                      parse_fileset_entry(topBuf, topReadLen, fileSize, kIOGraphicsBundleID, gfxSlice);
    if (topBuf) IOFree(topBuf, topReadLen);
    if (!fsOk) {
        vnode_close(vp, FREAD, ctx);
        return AccelLateBindVerdict::kSysKcIoFailed;
    }

    SubimageMeta accDiskMeta {}, gfxDiskMeta {};
    uint8_t *accNl = nullptr, *accStr = nullptr, *gfxNl = nullptr, *gfxStr = nullptr;
    size_t accNlBytes = 0u, accStrBytes = 0u, gfxNlBytes = 0u, gfxStrBytes = 0u;
    const bool symReadOk =
        read_subimage_symtab(vp, ctx, fileSize, accSlice, accDiskMeta, accNl, accNlBytes, accStr, accStrBytes) &&
        read_subimage_symtab(vp, ctx, fileSize, gfxSlice, gfxDiskMeta, gfxNl, gfxNlBytes, gfxStr, gfxStrBytes);
    vnode_close(vp, FREAD, ctx);
    auto freeSymtabs = [&]() {
        if (accNl)  { IOFree(accNl, accNlBytes);   accNl = nullptr; }
        if (accStr) { IOFree(accStr, accStrBytes); accStr = nullptr; }
        if (gfxNl)  { IOFree(gfxNl, gfxNlBytes);   gfxNl = nullptr; }
        if (gfxStr) { IOFree(gfxStr, gfxStrBytes); gfxStr = nullptr; }
    };
    if (!symReadOk) {
        freeSymtabs();
        return AccelLateBindVerdict::kSysKcIoFailed;
    }

    // Heap-allocate large scratch tables so init_latebind_bootkc stays well under the 4 KiB kernel stack guard.
    struct LateBindScratch {
        SymbolQuery accQ[(kAccelClassCount - 1u) * 4u + 2u];
        ObservedClassBinding bindings[kAccelClassCount];
        AccelResolvedLayout resolvedLayout;
    };
    LateBindScratch *sc = static_cast<LateBindScratch *>(IOMalloc(sizeof(LateBindScratch)));
    if (!sc) {
        freeSymtabs();
        return AccelLateBindVerdict::kSysKcIoFailed;
    }
    bzero(sc, sizeof(*sc));
    SymbolQuery *accQ = sc->accQ;
    uint32_t accQCount = 0u;
    SymbolQuery gfxQ[4u] {};
    uint32_t gfxQCount = 0u;
    for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
        const AccelClassSpec &sp = kAccel15ClassSpecs[c];
        SymbolQuery *dst = (sp.owner == kOwnerIOAccel2) ? (accQ + accQCount) : (gfxQ + gfxQCount);
        dst[0] = { sp.parentMetaSym,   0ULL, false };
        dst[1] = { sp.parentVtableSym, 0ULL, false };
        dst[2] = { sp.parentC2Sym,     0ULL, false };
        dst[3] = { sp.parentD2Sym,     0ULL, false };
        if (sp.owner == kOwnerIOAccel2) accQCount += 4u;
        else gfxQCount += 4u;
    }
    const uint32_t initCfgIdx = accQCount++;
    accQ[initCfgIdx] = { kSymInitConfigStructure, 0ULL, false };
    const uint32_t taskInitIdx = accQCount++;
    accQ[taskInitIdx] = { kSymIOAccelTaskInit, 0ULL, false };

    const bool symsOk =
        resolve_symtab_queries(accNl, accDiskMeta.nsyms, accStr, accDiskMeta.strsize, accQ, accQCount) &&
        resolve_symtab_queries(gfxNl, gfxDiskMeta.nsyms, gfxStr, gfxDiskMeta.strsize, gfxQ, gfxQCount);
    freeSymtabs();
    if (!symsOk) {
        IOFree(sc, sizeof(*sc));
        return AccelLateBindVerdict::kSymbolResolutionFailed;
    }

    // Gate 1A: Dual-anchor KASLR slide proof across IOAcceleratorFamily2 and IOGraphicsFamily.
    const uint64_t liveAccAnchor = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gLate.classes[0].parentMeta));
    const uint64_t liveGfxAnchor = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gLate.classes[kAccelClassCount - 1u].parentMeta));
    uint64_t slide = 0ULL;
    const bool slideOk = verify_dual_anchor_slide(liveGfxAnchor, gfxQ[0].diskAddr,
                                                  liveAccAnchor, accQ[0].diskAddr, slide);

    // Gate 1B: Verify live LC_UUID in kernel memory matches on-disk SysKC for both families.
    bool uuidOk = false;
    if (slideOk) {
        SubimageMeta liveAccMeta {}, liveGfxMeta {};
        const uint8_t *liveAccHdr = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(accSlice.vmaddr + slide));
        const uint8_t *liveGfxHdr = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(gfxSlice.vmaddr + slide));
        uuidOk = parse_subimage_meta(liveAccHdr, 4096u, 0ULL, false, liveAccMeta) &&
                 parse_subimage_meta(liveGfxHdr, 4096u, 0ULL, false, liveGfxMeta) &&
                 verify_live_uuid(accDiskMeta.uuid, liveAccMeta.uuid) &&
                 verify_live_uuid(gfxDiskMeta.uuid, liveGfxMeta.uuid);
    }

    const uint64_t accTextLo = accDiskMeta.textVmAddr + slide;
    const uint64_t accTextHi = accTextLo + accDiskMeta.textVmSize;
    const uint64_t gfxTextLo = gfxDiskMeta.textVmAddr + slide;
    const uint64_t gfxTextHi = gfxTextLo + gfxDiskMeta.textVmSize;

    NonVirtualFnCheck initCfgFn {};
    NonVirtualFnCheck taskInitFn {};
    if (slideOk && uuidOk) {
        initCfgFn.liveAddr = accQ[initCfgIdx].diskAddr + slide;
        taskInitFn.liveAddr = accQ[taskInitIdx].diskAddr + slide;
        if (initCfgFn.liveAddr >= accTextLo && initCfgFn.liveAddr + 4ULL <= accTextHi) {
            memcpy(initCfgFn.prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(initCfgFn.liveAddr)), 4u);
        }
        if (taskInitFn.liveAddr >= accTextLo && taskInitFn.liveAddr + 4ULL <= accTextHi) {
            memcpy(taskInitFn.prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(taskInitFn.liveAddr)), 4u);
        }
    }

    ObservedClassBinding *bindings = sc->bindings;
    uint32_t accCursor = 0u;
    uint32_t gfxCursor = 0u;
    for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
        const AccelClassSpec &sp = kAccel15ClassSpecs[c];
        const SymbolQuery *sq = (sp.owner == kOwnerIOAccel2) ? (accQ + accCursor) : (gfxQ + gfxCursor);
        if (sp.owner == kOwnerIOAccel2) accCursor += 4u;
        else gfxCursor += 4u;

        const uint64_t tLo = (sp.owner == kOwnerIOAccel2) ? accTextLo : gfxTextLo;
        const uint64_t tHi = (sp.owner == kOwnerIOAccel2) ? accTextHi : gfxTextHi;

        ObservedClassBinding &b = bindings[c];
        b.liveClassSize = gLate.classes[c].parentMeta->getClassSize();
        b.synthVtWithHdr = gLate.classes[c].leafVt;
        b.synthCapPtrs = kMaxClassSlots + kVtableHeaderPtrs + 1u;
        if (slideOk && uuidOk) {
            b.liveVtWithHdr = reinterpret_cast<const uintptr_t *>(static_cast<uintptr_t>(sq[1].diskAddr + slide));
            b.c2Addr = sq[2].diskAddr + slide;
            b.d2Addr = sq[3].diskAddr + slide;
            if (b.c2Addr >= tLo && b.c2Addr + 4ULL <= tHi) {
                memcpy(b.c2Prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(b.c2Addr)), 4u);
            }
            if (b.d2Addr >= tLo && b.d2Addr + 4ULL <= tHi) {
                memcpy(b.d2Prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(b.d2Addr)), 4u);
            }
        }
    }

    AccelResolvedLayout &resolvedLayout = sc->resolvedLayout;
    const AccelLateBindVerdict layV = resolve_15_class_layout(bindings, /*allowDynamicDiscovery=*/(slideOk && uuidOk), resolvedLayout);
    if (layV != AccelLateBindVerdict::kOk) {
        IOFree(sc, sizeof(*sc));
        gLate.armed = false;
        IOLog("garnetaccel: bootkc-latebind FAIL-CLOSED layout resolution (%s)\n", verdict_name(layV));
        return layV;
    }

    uintptr_t ownLo = 0u, ownHi = 0u;
    (void)garnetaccel::text_window(reinterpret_cast<uintptr_t>(&try_latebind_bootkc_once),
                                   static_cast<uintptr_t>(kmod_info.address),
                                   static_cast<uintptr_t>(kmod_info.size),
                                   &ownLo, &ownHi);

    const AccelLateBindReport rep = verify_and_synthesize_all_15_classes_for_layout(
        slideOk, uuidOk,
        accTextLo, accTextHi,
        gfxTextLo, gfxTextHi,
        initCfgFn, taskInitFn,
        bindings, resolvedLayout,
        ownLo, ownHi);

    AccelLateBindVerdict verdict = AccelLateBindVerdict::kGateCompareFailed;
    if (!arm_latebind_from_report(rep, gLate.armed, verdict)) {
        IOFree(sc, sizeof(*sc));
        IOLog("garnetaccel: bootkc-latebind FAIL-CLOSED (%s, class=%u, slot=%u)\n",
              verdict_name(verdict), rep.failingClassIdx, rep.failingSlot);
        return verdict;
    }

    gLate.totalSlots = resolvedLayout.totalSlots;
    for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
        gLate.classes[c].parentVt = bindings[c].liveVtWithHdr;
        gLate.classes[c].parentC2 = reinterpret_cast<ParentC2Fn>(static_cast<uintptr_t>(bindings[c].c2Addr));
        gLate.classes[c].parentD2 = reinterpret_cast<ParentD2Fn>(static_cast<uintptr_t>(bindings[c].d2Addr));
        gLate.classes[c].parentSize = resolvedLayout.classes[c].parentSize;
        gLate.classes[c].nSlots = resolvedLayout.classes[c].nSlots;
    }
    if (resolvedLayout.fromDynamicDiscovery) {
        IOLog("garnetaccel: bootkc-latebind ARMED (%u classes / %u slots verified, mode=dynamic-kc)\n",
              rep.classesVerified, rep.totalSlotsChecked);
    } else if (resolvedLayout.hasMatchedBuild) {
        IOLog("garnetaccel: bootkc-latebind ARMED (%u classes / %u slots verified, mode=%u%c%u)\n",
              rep.classesVerified, rep.totalSlotsChecked,
              resolvedLayout.matchedBuild.major,
              resolvedLayout.matchedBuild.train,
              resolvedLayout.matchedBuild.minor);
    } else {
        IOLog("garnetaccel: bootkc-latebind ARMED (%u classes / %u slots verified, mode=verified)\n",
              rep.classesVerified, rep.totalSlotsChecked);
    }
    IOFree(sc, sizeof(*sc));
    return AccelLateBindVerdict::kOk;
}

void accel_latebind_worker(void *, wait_result_t) {
    const uint64_t tStartNs = accel_lb_now_ns();
    uint32_t lastDemandMs = 0u;
    bool prevGfxResident = (lookup_metaclass("IOFramebuffer") != nullptr);
    AccelLateBindVerdict finalV = AccelLateBindVerdict::kTimedOut;

    for (;;) {
        if (__atomic_load_n(&gLate.stopping, __ATOMIC_ACQUIRE) != 0u) {
            finalV = AccelLateBindVerdict::kTimedOut;
            break;
        }
        const uint32_t elapsed = accel_lb_elapsed_ms(tStartNs);
        const bool gfxNow = (lookup_metaclass("IOFramebuffer") != nullptr);
        const bool accNow = (lookup_metaclass("IOGraphicsAccelerator2") != nullptr);
        const bool gfxJustArrived = (!prevGfxResident && gfxNow && !accNow);
        prevGfxResident = gfxNow;

        AccelLateBindVerdict attemptV = AccelLateBindVerdict::kSymbolResolutionFailed;
        if (all_parent_metaclasses_resident()) {
            IOLockLock(gLate.lock);
            if (!gLate.armed && __atomic_load_n(&gLate.stopping, __ATOMIC_ACQUIRE) == 0u) {
                attemptV = try_latebind_bootkc_once(/*requestDemandLoad=*/false);
                if (attemptV == AccelLateBindVerdict::kOk) gLate.verdict = attemptV;
            } else if (gLate.armed) {
                attemptV = AccelLateBindVerdict::kOk;
            }
            IOLockUnlock(gLate.lock);
        }

        const AccelRetryDecision dec = evaluate_retry_step(attemptV, elapsed, lastDemandMs, gfxJustArrived);
        if (dec.action == AccelRetryAction::kDone ||
            dec.action == AccelRetryAction::kFailClosed ||
            dec.action == AccelRetryAction::kTimeout) {
            finalV = dec.terminalVerdict;
            break;
        }

        if (dec.requestDemandLoad) {
            if (!gfxNow) (void)OSKextLoadKextWithIdentifier(kIOGraphicsBundleID);
            if (!accNow) (void)OSKextLoadKextWithIdentifier(kIOAccel2BundleID);
            lastDemandMs = elapsed;
        }

        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(dec.sleepMs, kMillisecondScale, &deadline);
        IOLockLock(gLate.lock);
        if (__atomic_load_n(&gLate.stopping, __ATOMIC_ACQUIRE) == 0u) {
            (void)IOLockSleepDeadline(gLate.lock, &gLate.wakeEvent, deadline, THREAD_UNINT);
        }
        IOLockUnlock(gLate.lock);
    }

    IOLockLock(gLate.lock);
    gLate.verdict = finalV;
    gLate.workerRunning = 0u;
    IOLockWakeup(gLate.lock, &gLate.doneEvent, false);
    IOLockUnlock(gLate.lock);

    if (finalV != AccelLateBindVerdict::kOk &&
        __atomic_load_n(&gLate.stopping, __ATOMIC_ACQUIRE) == 0u) {
        IOLog("garnetaccel: bootkc-latebind FAIL-CLOSED (%s, wait_ms=%u)\n",
              verdict_name(finalV), accel_lb_elapsed_ms(tStartNs));
    }
}

} // anonymous namespace

bool init_latebind_bootkc() {
    if (!bootkc_optin_allows()) {
        gLate.armed = false;
        gLate.verdict = AccelLateBindVerdict::kDisabled;
        IOLog("garnetaccel: bootkc-latebind disabled by boot-arg kill switch\n");
        return false;
    }

    ensure_accel_lb_lock();
    if (!gLate.lock) {
        gLate.armed = false;
        gLate.verdict = AccelLateBindVerdict::kSysKcIoFailed;
        return false;
    }

    bool spawnWorker = false;
    IOLockLock(gLate.lock);
    __atomic_store_n(&gLate.stopping, 0u, __ATOMIC_RELEASE);
    gLate.armed = false;
    const AccelLateBindVerdict firstV = try_latebind_bootkc_once(/*requestDemandLoad=*/true);
    if (firstV == AccelLateBindVerdict::kOk) {
        gLate.verdict = firstV;
    } else if (is_retryable_verdict(firstV)) {
        gLate.verdict = AccelLateBindVerdict::kWaitingSysKC;
        gLate.workerRunning = 1u;
        spawnWorker = true;
    } else {
        gLate.verdict = firstV;
    }
    const bool ok = gLate.armed;
    IOLockUnlock(gLate.lock);

    if (spawnWorker) {
        IOLog("garnetaccel: bootkc-latebind deferring until IOGraphicsFamily + IOAcceleratorFamily2 load (timeout=%u ms)\n",
              kDeferredTimeoutMs);
        thread_t th = nullptr;
        if (kernel_thread_start(&accel_latebind_worker, nullptr, &th) != KERN_SUCCESS) {
            IOLockLock(gLate.lock);
            gLate.verdict = AccelLateBindVerdict::kSymbolResolutionFailed;
            gLate.workerRunning = 0u;
            IOLockWakeup(gLate.lock, &gLate.doneEvent, false);
            IOLockUnlock(gLate.lock);
            return false;
        }
        thread_deallocate(th);
        return true;
    }
    return ok;
}

void shutdown_latebind_bootkc() {
    __atomic_store_n(&gLate.stopping, 1u, __ATOMIC_RELEASE);
    if (!gLate.lock) {
        gLate.armed = false;
        return;
    }
    IOLockLock(gLate.lock);
    IOLockWakeup(gLate.lock, &gLate.wakeEvent, false);
    if (gLate.workerRunning != 0u) {
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(1500u, kMillisecondScale, &deadline);
        while (gLate.workerRunning != 0u) {
            if (IOLockSleepDeadline(gLate.lock, &gLate.doneEvent, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
                break;
            }
        }
    }
    gLate.armed = false;
    IOLockWakeup(gLate.lock, &gLate.doneEvent, false);
    IOLockUnlock(gLate.lock);
}

const char *latebind_status_name() {
    if (!gLate.lock) return verdict_name(gLate.verdict);
    IOLockLock(gLate.lock);
    const AccelLateBindVerdict v = gLate.verdict;
    IOLockUnlock(gLate.lock);
    return verdict_name(v);
}

} // namespace garnetaccel_latebind

extern "C" kern_return_t garnetaccel_bootkc_start(void) {
    (void)garnetaccel_latebind::init_latebind_bootkc();
    return KERN_SUCCESS;
}

extern "C" kern_return_t garnetaccel_bootkc_stop(void) {
    garnetaccel_latebind::shutdown_latebind_bootkc();
    return KERN_SUCCESS;
}

#endif // GARNET_BOOTKC_LATEBIND
