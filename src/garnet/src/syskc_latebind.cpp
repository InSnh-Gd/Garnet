//
//  syskc_latebind.cpp — Kernel SystemKernelExtensions.kc late-binder for
//  BootKC-injected Garnet.kext (gated behind GARNET_BOOTKC_LATEBIND=1 / garnet-bootkc=1).
//
//  Uses strictly BootKC-exported KPIs: OSMetaClass, OSKextLoadKextWithIdentifier,
//  vnode_open/vn_rdwr, OSObject::operator new/delete.
//
#ifndef GARNET_BOOTKC_LATEBIND
#define GARNET_BOOTKC_LATEBIND 0
#endif

#include "syskc_latebind.hpp"
#include "syskc_latebind_pure.h"
#include "GarnetDriver.hpp"
#include "amd/rdna4_log.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/vnode.h>

extern "C" {
extern kmod_info_t kmod_info;
void *garnet_osobject_new(size_t size) __asm__("__ZN8OSObjectnwEm");
void  garnet_osobject_delete(void *ptr, size_t size) __asm__("__ZN8OSObjectdlEPvm");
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

namespace garnet_latebind {

namespace {

using ParentC2Fn    = void (*)(void *self, const OSMetaClass *meta);
using ParentD2Fn    = void (*)(void *self);
using HandleEventFn = IOReturn (*)(void *self, int event, void *info);

constexpr size_t kHdrReadCap = 256u * 1024u;
constexpr uint32_t kVtStoragePtrs = kMaxVtableSlots + kVtableHeaderPtrs + 1u;

struct PrimaryFbLateExtra {
    GarnetDriver *driver;
    uint32_t      flags;
    uint32_t      reserved;
};

class LateMetaClass final : public OSMetaClass {
public:
    using AllocFn = OSObject *(*)(const OSMetaClass *meta);

    static void *operator new(size_t, void *p) noexcept { return p; }
    using OSMetaClass::operator delete;

    LateMetaClass(const char *name, const OSMetaClass *superMeta,
                  unsigned int size, AllocFn allocFn)
        : OSMetaClass(name, superMeta, size), fAlloc(allocFn) {}

    OSObject *alloc() const override {
        return fAlloc ? fAlloc(this) : nullptr;
    }

private:
    AllocFn fAlloc;
};

const OSMetaClass *lookup_metaclass(const char *name) {
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(name);
    if (!sym) return nullptr;
    const OSMetaClass *mc = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return mc;
}

struct LateBindState {
    IOLock          *lock             { nullptr };
    bool             attempted        { false };
    bool             armed            { false };
    bool             compiledLateBind { false };
    uint32_t         workerRunning    { 0u };
    uint32_t         stopping         { 0u };
    int              wakeEvent        { 0 };
    int              doneEvent        { 0 };
    LateBindStatus   status           { LateBindStatus::kDisabled };
    uint64_t         slide            { 0ULL };
    uint32_t         parentClassSize  { 0u };
    uint32_t         extraOffset      { 0u };
    uint32_t         instanceBytes    { 0u };
    const OSMetaClass *fbParentMeta   { nullptr };
    const uintptr_t *fbParentVt       { nullptr };
    ParentC2Fn       fbParentC2       { nullptr };
    ParentD2Fn       fbParentD2       { nullptr };
    HandleEventFn    fbHandleEvent    { nullptr };
    uintptr_t        fbLeafVt[kVtStoragePtrs] {};
    alignas(LateMetaClass) uint8_t fbMetaStorage[sizeof(LateMetaClass)] {};
    LateMetaClass   *fbLeafMeta       { nullptr };
};

LateBindState gState {};

uint64_t lb_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

uint32_t lb_elapsed_ms(uint64_t startNs) {
    const uint64_t cur = lb_now_ns();
    return (cur >= startNs) ? static_cast<uint32_t>((cur - startNs) / 1000000ull) : 0u;
}

void ensure_lb_lock() {
    if (gState.lock) return;
    IOLock *l = IOLockAlloc();
    if (l && !OSCompareAndSwapPtr(nullptr, l, &gState.lock)) IOLockFree(l);
}

PrimaryFbLateExtra *late_fb_extra(void *self) {
    return reinterpret_cast<PrimaryFbLateExtra *>(static_cast<uint8_t *>(self) + gState.extraOffset);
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

void late_fb_d1(void *self) {
    if (gState.extraOffset >= gState.parentClassSize && gState.instanceBytes >= gState.extraOffset + sizeof(PrimaryFbLateExtra)) {
        late_fb_extra(self)->driver = nullptr;
    }
    if (gState.fbParentD2) gState.fbParentD2(self);
    if (gState.fbLeafMeta) gState.fbLeafMeta->instanceDestructed();
}

void late_fb_d0(void *self) {
    late_fb_d1(self);
    garnet_osobject_delete(self, gState.instanceBytes);
}

const OSMetaClass *late_fb_get_metaclass(const void *) {
    return gState.fbLeafMeta;
}

// Fail-closed safe-stub overrides covering probe(), start(), and all 8 IOFramebuffer
// pure-virtual slots so a synthesized vtable can never dispatch to ___cxa_pure_virtual
// and never hijacks UEFI GOP before full display ops are wired.
IOService *late_fb_probe(void *, IOService *, SInt32 *) { return nullptr; }
bool       late_fb_start(void *, IOService *) { return false; }
void      *late_fb_pure_null(void *, ...) { return nullptr; }
const char *late_fb_pure_pixel_formats(void *) { return ""; }
uint32_t   late_fb_pure_zero_u32(void *) { return 0u; }
uint64_t   late_fb_pure_zero_u64(void *, uint32_t, int32_t) { return 0ULL; }
IOReturn   late_fb_pure_unsupported(void *, ...) { return kIOReturnUnsupported; }

OSObject *late_fb_alloc(const OSMetaClass *meta) {
    if (!gState.armed || !gState.fbParentC2 || !gState.fbParentVt || !meta || gState.instanceBytes == 0u) return nullptr;
    void *mem = garnet_osobject_new(gState.instanceBytes);
    if (!mem) return nullptr;
    bzero(mem, gState.instanceBytes);
    gState.fbParentC2(mem, meta);
    if (*reinterpret_cast<const uintptr_t **>(mem) != (gState.fbParentVt + kVtableHeaderPtrs)) {
        RDNA4LOG("bootkc-latebind: IOFramebuffer::C2 wrote unexpected vptr");
        garnet_osobject_delete(mem, gState.instanceBytes);
        return nullptr;
    }
    *reinterpret_cast<uintptr_t **>(mem) = gState.fbLeafVt + kVtableHeaderPtrs;
    meta->instanceConstructed();
    return reinterpret_cast<OSObject *>(mem);
}

void own_text_bounds(uintptr_t anchor, uintptr_t &lo, uintptr_t &hi) {
    const uintptr_t kaddr = static_cast<uintptr_t>(kmod_info.address);
    const uintptr_t ksize = static_cast<uintptr_t>(kmod_info.size);
    if (kaddr != 0u && ksize != 0u && anchor >= kaddr && (anchor - kaddr) < ksize) {
        lo = kaddr;
        hi = kaddr + ksize;
        return;
    }
    lo = anchor - 0x400000u;
    hi = anchor + 0x400000u;
}

void demand_load_syskc_families(bool needGfx, bool needAcc) {
    if (needGfx) (void)OSKextLoadKextWithIdentifier(kIOGraphicsBundleID);
    if (needAcc) (void)OSKextLoadKextWithIdentifier(kIOAccel2BundleID);
}

LateBindStatus resolve_and_verify_syskc(bool registerClasses, bool requestDemandLoad) {
    const OSMetaClass *liveFbMeta = lookup_metaclass("IOFramebuffer");
    const OSMetaClass *liveAccMeta = lookup_metaclass("IOGraphicsAccelerator2");
    if (requestDemandLoad && (!liveFbMeta || !liveAccMeta)) {
        demand_load_syskc_families(!liveFbMeta, !liveAccMeta);
        if (!liveFbMeta)  liveFbMeta  = lookup_metaclass("IOFramebuffer");
        if (!liveAccMeta) liveAccMeta = lookup_metaclass("IOGraphicsAccelerator2");
    }
    // Require both SysKC families before opening SystemKernelExtensions.kc so
    // dual-anchor KASLR proof never falls back to a single anchor and early-boot
    // retries avoid repeated 352 MiB vnode reads.
    if (!liveFbMeta || !liveAccMeta) return LateBindStatus::kMissingSymbol;

    const uint32_t liveFbClassSize = liveFbMeta->getClassSize();
    const uint32_t extraOff = (liveFbClassSize + 15u) & ~15u;
    const uint32_t totalInstBytes = extraOff + static_cast<uint32_t>(sizeof(PrimaryFbLateExtra));
    const LateBindStatus layoutSt = validate_late_instance_layout(liveFbClassSize, extraOff, totalInstBytes);
    if (layoutSt != LateBindStatus::kOk) return layoutSt;

    // liveAccMeta already verified non-null above.

    vfs_context_t ctx = vfs_context_current();
    if (!ctx) return LateBindStatus::kOpenFailed;

    vnode_t vp = nullptr;
    if (vnode_open(kSysKCPath, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0 || !vp) {
        return LateBindStatus::kOpenFailed;
    }

    struct vnode_attr va {};
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) != 0 || !VATTR_IS_SUPPORTED(&va, va_data_size)) {
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }
    const uint64_t fileSize = static_cast<uint64_t>(va.va_data_size);
    if (fileSize < 64ULL || fileSize > kMaxSysKCFileBytes) {
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kInvalidHeader;
    }

    const size_t topReadLen = (fileSize < kHdrReadCap) ? static_cast<size_t>(fileSize) : kHdrReadCap;
    uint8_t *topBuf = static_cast<uint8_t *>(IOMalloc(topReadLen));
    if (!topBuf) {
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }
    if (!read_exact_vnode(vp, ctx, 0, topBuf, topReadLen)) {
        IOFree(topBuf, topReadLen);
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }

    FilesetEntrySlice gfxSlice {};
    LateBindStatus st = parse_fileset_entry(topBuf, topReadLen, fileSize, kIOGraphicsBundleID, gfxSlice);
    FilesetEntrySlice accSlice {};
    const bool haveAccSlice =
        (liveAccMeta != nullptr) &&
        (parse_fileset_entry(topBuf, topReadLen, fileSize, kIOAccel2BundleID, accSlice) == LateBindStatus::kOk);
    IOFree(topBuf, topReadLen);
    if (st != LateBindStatus::kOk) {
        vnode_close(vp, FREAD, ctx);
        return st;
    }

    constexpr size_t kSubHdrReadLen = 16384u;
    uint8_t *subBuf = static_cast<uint8_t *>(IOMalloc(kSubHdrReadLen));
    if (!subBuf) {
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }
    const size_t gfxHdrLen = (fileSize - gfxSlice.fileoff < kSubHdrReadLen)
        ? static_cast<size_t>(fileSize - gfxSlice.fileoff) : kSubHdrReadLen;
    if (!read_exact_vnode(vp, ctx, static_cast<off_t>(gfxSlice.fileoff), subBuf, gfxHdrLen)) {
        IOFree(subBuf, kSubHdrReadLen);
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }
    SubimageMeta gfxMeta {};
    st = parse_subimage_meta(subBuf, gfxHdrLen, fileSize, true, gfxMeta);
    if (st != LateBindStatus::kOk) {
        IOFree(subBuf, kSubHdrReadLen);
        vnode_close(vp, FREAD, ctx);
        return st;
    }

    // When IOAcceleratorFamily2 is also resident, read its on-disk subimage header + symtab
    // to perform full dual-anchor KASLR slide proof and on-disk vs live LC_UUID verification.
    SubimageMeta accDiskMeta {};
    uint64_t diskAccMetaAddr = 0ULL;
    bool haveAccDiskAnchor = false;
    if (haveAccSlice) {
        const size_t accHdrLen = (fileSize - accSlice.fileoff < kSubHdrReadLen)
            ? static_cast<size_t>(fileSize - accSlice.fileoff) : kSubHdrReadLen;
        if (!read_exact_vnode(vp, ctx, static_cast<off_t>(accSlice.fileoff), subBuf, accHdrLen)) {
            IOFree(subBuf, kSubHdrReadLen);
            vnode_close(vp, FREAD, ctx);
            return LateBindStatus::kReadFailed;
        }
        st = parse_subimage_meta(subBuf, accHdrLen, fileSize, true, accDiskMeta);
        if (st != LateBindStatus::kOk) {
            IOFree(subBuf, kSubHdrReadLen);
            vnode_close(vp, FREAD, ctx);
            return st;
        }
        const size_t accNlistBytes = static_cast<size_t>(accDiskMeta.nsyms) * 16u;
        const size_t accStrBytes   = static_cast<size_t>(accDiskMeta.strsize);
        uint8_t *accNlist = static_cast<uint8_t *>(IOMalloc(accNlistBytes));
        uint8_t *accStr   = static_cast<uint8_t *>(IOMalloc(accStrBytes));
        if (!accNlist || !accStr) {
            if (accNlist) IOFree(accNlist, accNlistBytes);
            if (accStr)   IOFree(accStr, accStrBytes);
            IOFree(subBuf, kSubHdrReadLen);
            vnode_close(vp, FREAD, ctx);
            return LateBindStatus::kReadFailed;
        }
        const bool accReadOk =
            read_exact_vnode(vp, ctx, static_cast<off_t>(accDiskMeta.symoff), accNlist, accNlistBytes) &&
            read_exact_vnode(vp, ctx, static_cast<off_t>(accDiskMeta.stroff), accStr, accStrBytes);
        SymbolQuery accQ[1] = { { kSymIOGraphicsAccel2Meta, 0ULL, false } };
        const LateBindStatus accSymSt = accReadOk
            ? resolve_symtab_queries(accNlist, accDiskMeta.nsyms, accStr, accDiskMeta.strsize, accQ, 1u)
            : LateBindStatus::kReadFailed;
        IOFree(accNlist, accNlistBytes);
        IOFree(accStr, accStrBytes);
        if (accSymSt != LateBindStatus::kOk) {
            IOFree(subBuf, kSubHdrReadLen);
            vnode_close(vp, FREAD, ctx);
            return accSymSt;
        }
        diskAccMetaAddr = accQ[0].diskAddr;
        haveAccDiskAnchor = true;
    }
    IOFree(subBuf, kSubHdrReadLen);

    const size_t nlistBytes = static_cast<size_t>(gfxMeta.nsyms) * 16u;
    const size_t strBytes   = static_cast<size_t>(gfxMeta.strsize);
    uint8_t *nlistBuf = static_cast<uint8_t *>(IOMalloc(nlistBytes));
    uint8_t *strBuf   = static_cast<uint8_t *>(IOMalloc(strBytes));
    if (!nlistBuf || !strBuf) {
        if (nlistBuf) IOFree(nlistBuf, nlistBytes);
        if (strBuf)   IOFree(strBuf, strBytes);
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }
    const bool readSymOk =
        read_exact_vnode(vp, ctx, static_cast<off_t>(gfxMeta.symoff), nlistBuf, nlistBytes) &&
        read_exact_vnode(vp, ctx, static_cast<off_t>(gfxMeta.stroff), strBuf, strBytes);
    vnode_close(vp, FREAD, ctx);
    if (!readSymOk) {
        IOFree(nlistBuf, nlistBytes);
        IOFree(strBuf, strBytes);
        return LateBindStatus::kReadFailed;
    }

    SymbolQuery queries[5] = {
        { kSymIOFramebufferMeta,        0ULL, false },
        { kSymIOFramebufferVtable,      0ULL, false },
        { kSymIOFramebufferC2,          0ULL, false },
        { kSymIOFramebufferD2,          0ULL, false },
        { kSymIOFramebufferHandleEvent, 0ULL, false },
    };
    st = resolve_symtab_queries(nlistBuf, gfxMeta.nsyms, strBuf, gfxMeta.strsize, queries, 5u);
    auto freeGfxSymtab = [&]() {
        if (nlistBuf) { IOFree(nlistBuf, nlistBytes); nlistBuf = nullptr; }
        if (strBuf)   { IOFree(strBuf, strBytes);     strBuf = nullptr; }
    };
    if (st != LateBindStatus::kOk) {
        freeGfxSymtab();
        return st;
    }

    uint64_t slide = 0ULL;
    const uint64_t liveFbAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(liveFbMeta));
    if (!haveAccDiskAnchor || !liveAccMeta) {
        freeGfxSymtab();
        return LateBindStatus::kMissingSymbol;
    }
    const uint64_t liveAccAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(liveAccMeta));
    st = verify_dual_anchor_slide(liveFbAddr, queries[0].diskAddr, liveAccAddr, diskAccMetaAddr, slide);
    if (st != LateBindStatus::kOk) {
        freeGfxSymtab();
        return st;
    }

    // Gate 1B: Verify live mach_header_64 LC_UUID at slid fileset vmaddr matches on-disk SysKC.
    const uint8_t *liveGfxHdr = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(gfxSlice.vmaddr + slide));
    SubimageMeta liveMeta {};
    st = parse_subimage_meta(liveGfxHdr, 4096u, 0ULL, false, liveMeta);
    if (st != LateBindStatus::kOk) { freeGfxSymtab(); return st; }
    st = verify_live_uuid(gfxMeta.uuid, liveMeta.uuid);
    if (st != LateBindStatus::kOk) { freeGfxSymtab(); return st; }

    // Cross-check IOAcceleratorFamily2 live LC_UUID against on-disk SysKC UUID when resident.
    if (haveAccDiskAnchor) {
        const uint8_t *liveAccHdr = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(accSlice.vmaddr + slide));
        SubimageMeta liveAccHdrMeta {};
        st = parse_subimage_meta(liveAccHdr, 4096u, 0ULL, false, liveAccHdrMeta);
        if (st != LateBindStatus::kOk) { freeGfxSymtab(); return st; }
        st = verify_live_uuid(accDiskMeta.uuid, liveAccHdrMeta.uuid);
        if (st != LateBindStatus::kOk) { freeGfxSymtab(); return st; }
    }

    // Gate 2A: Verify C2, D2, and non-virtual IOFramebuffer::handleEvent lie inside slid __TEXT & start with x86_64 prologue.
    const uint64_t textLo = gfxMeta.textVmAddr + slide;
    const uint64_t textHi = textLo + gfxMeta.textVmSize;
    const uint64_t liveC2 = queries[2].diskAddr + slide;
    const uint64_t liveD2 = queries[3].diskAddr + slide;
    const uint64_t liveHe = queries[4].diskAddr + slide;
    if ((st = verify_x86_64_prologue(reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(liveC2)), liveC2, textLo, textHi)) != LateBindStatus::kOk) { freeGfxSymtab(); return st; }
    if ((st = verify_x86_64_prologue(reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(liveD2)), liveD2, textLo, textHi)) != LateBindStatus::kOk) { freeGfxSymtab(); return st; }
    if ((st = verify_x86_64_prologue(reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(liveHe)), liveHe, textLo, textHi)) != LateBindStatus::kOk) { freeGfxSymtab(); return st; }

    // Gate 2B: Identify the unique kernel pure-virtual trap target in liveVt (appearing
    // exactly kIOFramebufferPureCount times outside IOGraphicsFamily __TEXT) without a
    // static ___cxa_pure_virtual link dependency, then verify layout & patch all 8 slots.
    const uintptr_t *liveVt = reinterpret_cast<const uintptr_t *>(static_cast<uintptr_t>(queries[1].diskAddr + slide));
    uint32_t probeSlots = 0u;
    if ((st = measure_vtable_slots(liveVt, kIOFramebufferMinSlots, kMaxVtableSlots, probeSlots)) != LateBindStatus::kOk) {
        freeGfxSymtab();
        return st;
    }
    uintptr_t pureVirtAddr = 0u;
    uint32_t uniquePureCandidates = 0u;
    for (uint32_t i = 0u; i < probeSlots; ++i) {
        const uintptr_t cand = liveVt[2u + i];
        if (cand == 0u || (cand >= textLo && cand < textHi)) continue;
        bool seenEarlier = false;
        for (uint32_t j = 0u; j < i; ++j) {
            if (liveVt[2u + j] == cand) { seenEarlier = true; break; }
        }
        if (seenEarlier) continue;
        uint32_t hits = 0u;
        for (uint32_t j = i; j < probeSlots; ++j) {
            if (liveVt[2u + j] == cand) ++hits;
        }
        if (hits == kIOFramebufferPureCount) {
            pureVirtAddr = cand;
            ++uniquePureCandidates;
        }
    }
    if (uniquePureCandidates != 1u || pureVirtAddr == 0u) {
        freeGfxSymtab();
        return LateBindStatus::kVtablePureMismatch;
    }
    PrimaryFbResolvedLayout fbLayout {};
    st = resolve_ioframebuffer_layout(nlistBuf, gfxMeta.nsyms, strBuf, gfxMeta.strsize,
                                      slide, liveVt, liveFbClassSize, pureVirtAddr, fbLayout);
    freeGfxSymtab();
    if (st != LateBindStatus::kOk) return st;

    VtableSlotCheck pureChecks[kIOFramebufferPureCount] {};
    for (uint32_t i = 0u; i < kIOFramebufferPureCount; ++i) {
        pureChecks[i] = { fbLayout.pureSlots[i], 0ULL, true };
    }
    const ParentClassSpec fbSpec = {
        "AMDGarnetPrimaryFramebuffer",
        "IOFramebuffer",
        fbLayout.classSize,
        fbLayout.nslots,
    };
    const VtableGateDetail vtDet = verify_parent_vtable(
        liveVt, liveFbClassSize, fbSpec, pureChecks, kIOFramebufferPureCount, pureVirtAddr);
    if (vtDet.status != LateBindStatus::kOk) return vtDet.status;

    // Synthesize late-bound vtable patching dynamically resolved D1, D0, getMetaClass,
    // fail-closed probe/start, and all 8 pure-virtual slots; fail closed if any pure remains.
    uintptr_t ownLo = 0u, ownHi = 0u;
    own_text_bounds(reinterpret_cast<uintptr_t>(&late_fb_d1), ownLo, ownHi);
    const SlotPatch patches[13] = {
        { fbLayout.slots.d1,                  reinterpret_cast<uintptr_t>(&late_fb_d1) },
        { fbLayout.slots.d0,                  reinterpret_cast<uintptr_t>(&late_fb_d0) },
        { fbLayout.slots.getMetaClass,        reinterpret_cast<uintptr_t>(&late_fb_get_metaclass) },
        { fbLayout.slots.probe,               reinterpret_cast<uintptr_t>(&late_fb_probe) },
        { fbLayout.slots.start,               reinterpret_cast<uintptr_t>(&late_fb_start) },
        { fbLayout.slots.getApertureRange,    reinterpret_cast<uintptr_t>(&late_fb_pure_null) },
        { fbLayout.slots.getPixelFormats,     reinterpret_cast<uintptr_t>(&late_fb_pure_pixel_formats) },
        { fbLayout.slots.getDisplayModeCount, reinterpret_cast<uintptr_t>(&late_fb_pure_zero_u32) },
        { fbLayout.slots.getDisplayModes,     reinterpret_cast<uintptr_t>(&late_fb_pure_unsupported) },
        { fbLayout.slots.getInfoForMode,      reinterpret_cast<uintptr_t>(&late_fb_pure_unsupported) },
        { fbLayout.slots.getPixelFmtsForMode, reinterpret_cast<uintptr_t>(&late_fb_pure_zero_u64) },
        { fbLayout.slots.getPixelInfo,        reinterpret_cast<uintptr_t>(&late_fb_pure_unsupported) },
        { fbLayout.slots.getCurrentMode,      reinterpret_cast<uintptr_t>(&late_fb_pure_unsupported) },
    };
    st = synthesize_vtable(gState.fbLeafVt, kVtStoragePtrs, liveVt, fbLayout.nslots,
                           patches, 13u, ownLo, ownHi, nullptr, pureVirtAddr);
    if (st != LateBindStatus::kOk) return st;

    gState.slide           = slide;
    gState.parentClassSize = fbLayout.classSize;
    gState.extraOffset     = extraOff;
    gState.instanceBytes   = totalInstBytes;
    gState.fbParentMeta    = liveFbMeta;
    gState.fbParentVt      = liveVt;
    gState.fbParentC2      = reinterpret_cast<ParentC2Fn>(static_cast<uintptr_t>(liveC2));
    gState.fbParentD2      = reinterpret_cast<ParentD2Fn>(static_cast<uintptr_t>(liveD2));
    gState.fbHandleEvent   = reinterpret_cast<HandleEventFn>(static_cast<uintptr_t>(liveHe));

    // Register verified LateMetaClass without publishing an active IOCatalogue PCI match
    // until full primary framebuffer display operations are wired; probe()/start() also fail
    // closed to UEFI GOP/VESA and 0 ___cxa_pure_virtual entries remain in gState.fbLeafVt.
    if (registerClasses) {
        void *modHandle = OSMetaClass::preModLoad("org.garnet.driver.late");
        if (!modHandle) return LateBindStatus::kMetaClassRegFailed;
        gState.fbLeafMeta = new (gState.fbMetaStorage) LateMetaClass(
            "AMDGarnetPrimaryFramebuffer", liveFbMeta,
            static_cast<unsigned int>(gState.instanceBytes), &late_fb_alloc);
        const IOReturn kr = OSMetaClass::postModLoad(modHandle);
        if (kr != kIOReturnSuccess) {
            gState.fbLeafMeta = nullptr;
            return LateBindStatus::kMetaClassRegFailed;
        }
    }

    gState.armed = true;
    return LateBindStatus::kOk;
}

void publish_latebind_outcome(GarnetDriver *driver, LateBindStatus st, bool compiledLateBind, uint32_t waitMs) {
    if (st == LateBindStatus::kOk) {
        RDNA4LOG("bootkc-latebind: ARMED (slide=%#llx, mode=%s, wait_ms=%u)",
                 static_cast<unsigned long long>(gState.slide),
                 compiledLateBind ? "active" : "diagnostic", waitMs);
        if (driver) {
            driver->setProperty("Garnet,BootKCLateBind",
                                compiledLateBind ? "armed" : "diagnostic-ok");
        }
        return;
    }
    RDNA4LOG("bootkc-latebind: FAIL-CLOSED (%s, wait_ms=%u) — registering zero late-bound classes",
             status_name(st), waitMs);
    if (driver) driver->setProperty("Garnet,BootKCLateBind", status_name(st));
}

void latebind_worker_main(void *arg, wait_result_t) {
    GarnetDriver *driver = static_cast<GarnetDriver *>(arg);
    const uint64_t tStartNs = lb_now_ns();
    uint32_t lastDemandMs = 0u;
    bool prevGfxResident = (lookup_metaclass("IOFramebuffer") != nullptr);
    bool compiled = false;
    LateBindStatus finalSt = LateBindStatus::kTimedOut;

    IOLockLock(gState.lock);
    compiled = gState.compiledLateBind;
    IOLockUnlock(gState.lock);

    for (;;) {
        if (__atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) != 0u) {
            finalSt = LateBindStatus::kTimedOut;
            break;
        }
        const uint32_t elapsed = lb_elapsed_ms(tStartNs);
        const bool gfxNow = (lookup_metaclass("IOFramebuffer") != nullptr);
        const bool accNow = (lookup_metaclass("IOGraphicsAccelerator2") != nullptr);
        const bool gfxJustArrived = (!prevGfxResident && gfxNow && !accNow);
        prevGfxResident = gfxNow;

        LateBindStatus attemptSt = LateBindStatus::kMissingSymbol;
        if (gfxNow && accNow) {
            IOLockLock(gState.lock);
            if (!gState.armed && __atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) == 0u) {
                attemptSt = resolve_and_verify_syskc(compiled, /*requestDemandLoad=*/false);
                if (attemptSt == LateBindStatus::kOk) gState.status = attemptSt;
            } else if (gState.armed) {
                attemptSt = LateBindStatus::kOk;
            }
            IOLockUnlock(gState.lock);
        }

        const RetryDecision dec = evaluate_retry_step(attemptSt, elapsed, lastDemandMs, gfxJustArrived);
        if (dec.action == RetryAction::kDone ||
            dec.action == RetryAction::kFailClosed ||
            dec.action == RetryAction::kTimeout) {
            finalSt = dec.terminalStatus;
            break;
        }

        if (dec.requestDemandLoad) {
            demand_load_syskc_families(!gfxNow, !accNow);
            lastDemandMs = elapsed;
        }

        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(dec.sleepMs, kMillisecondScale, &deadline);
        IOLockLock(gState.lock);
        if (__atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) == 0u) {
            (void)IOLockSleepDeadline(gState.lock, &gState.wakeEvent, deadline, THREAD_UNINT);
        }
        IOLockUnlock(gState.lock);
    }

    const uint32_t totalWaitMs = lb_elapsed_ms(tStartNs);
    IOLockLock(gState.lock);
    gState.status = finalSt;
    gState.workerRunning = 0u;
    IOLockWakeup(gState.lock, &gState.doneEvent, false);
    IOLockUnlock(gState.lock);

    if (__atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) == 0u) {
        publish_latebind_outcome(driver, finalSt, compiled, totalWaitMs);
    }
    if (driver) driver->release();
}

} // anonymous namespace

bool on_driver_ready(GarnetDriver *driver) {
    uint32_t bootArgVal = 0u;
    const bool argPresent = PE_parse_boot_argn("garnet-bootkc", &bootArgVal, sizeof(bootArgVal));
    const bool compiledLateBind = (GARNET_BOOTKC_LATEBIND != 0);

    if (!bootkc_latebind_active(compiledLateBind, argPresent, bootArgVal)) {
        gState.status = LateBindStatus::kDisabled;
        if (driver) driver->setProperty("Garnet,BootKCLateBind", "disabled");
        return true;
    }

    ensure_lb_lock();
    if (!gState.lock) {
        gState.status = LateBindStatus::kReadFailed;
        if (driver) driver->setProperty("Garnet,BootKCLateBind", status_name(gState.status));
        return !compiledLateBind;
    }

    bool spawnWorker = false;
    IOLockLock(gState.lock);
    __atomic_store_n(&gState.stopping, 0u, __ATOMIC_RELEASE);
    gState.compiledLateBind = compiledLateBind;
    if (!gState.attempted) {
        gState.attempted = true;
        const LateBindStatus firstSt = resolve_and_verify_syskc(compiledLateBind, /*requestDemandLoad=*/true);
        if (firstSt == LateBindStatus::kOk) {
            gState.status = firstSt;
        } else if (is_retryable_status(firstSt)) {
            gState.status = LateBindStatus::kWaitingSysKC;
            gState.workerRunning = 1u;
            spawnWorker = true;
        } else {
            gState.status = firstSt;
        }
    }
    const LateBindStatus st = gState.status;
    IOLockUnlock(gState.lock);

    if (spawnWorker) {
        RDNA4LOG("bootkc-latebind: deferring until IOGraphicsFamily + IOAcceleratorFamily2 load (timeout=%u ms)",
                 kDeferredTimeoutMs);
        if (driver) {
            driver->setProperty("Garnet,BootKCLateBind", status_name(LateBindStatus::kWaitingSysKC));
            driver->retain();
        }
        thread_t th = nullptr;
        const kern_return_t kr = kernel_thread_start(&latebind_worker_main, driver, &th);
        if (kr != KERN_SUCCESS) {
            IOLockLock(gState.lock);
            gState.status = LateBindStatus::kMissingSymbol;
            gState.workerRunning = 0u;
            IOLockWakeup(gState.lock, &gState.doneEvent, false);
            IOLockUnlock(gState.lock);
            if (driver) driver->release();
            publish_latebind_outcome(driver, LateBindStatus::kMissingSymbol, compiledLateBind, 0u);
            return !compiledLateBind;
        }
        thread_deallocate(th);
        return true;
    }

    if (st == LateBindStatus::kWaitingSysKC) {
        return true;
    }
    publish_latebind_outcome(driver, st, compiledLateBind, 0u);
    return (st == LateBindStatus::kOk) || !compiledLateBind;
}

bool wait_until_settled(uint32_t maxWaitMs, LateBindStatus *outStatus) {
    if (!gState.lock) {
        if (outStatus) *outStatus = gState.status;
        return true;
    }
    const uint64_t t0 = lb_now_ns();
    IOLockLock(gState.lock);
    while (gState.workerRunning != 0u && __atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) == 0u) {
        const uint32_t spent = lb_elapsed_ms(t0);
        if (spent >= maxWaitMs) break;
        const uint32_t rem = maxWaitMs - spent;
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(rem < 250u ? rem : 250u, kMillisecondScale, &deadline);
        (void)IOLockSleepDeadline(gState.lock, &gState.doneEvent, deadline, THREAD_UNINT);
    }
    const bool settled = (gState.workerRunning == 0u);
    if (outStatus) *outStatus = gState.status;
    IOLockUnlock(gState.lock);
    return settled;
}

void on_driver_stop() {
    __atomic_store_n(&gState.stopping, 1u, __ATOMIC_RELEASE);
    if (!gState.lock) {
        gState.armed = false;
        return;
    }
    IOLockLock(gState.lock);
    IOLockWakeup(gState.lock, &gState.wakeEvent, false);
    if (gState.workerRunning != 0u) {
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(1500u, kMillisecondScale, &deadline);
        while (gState.workerRunning != 0u) {
            if (IOLockSleepDeadline(gState.lock, &gState.doneEvent, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
                break;
            }
        }
    }
    gState.armed = false;
    IOLockWakeup(gState.lock, &gState.doneEvent, false);
    IOLockUnlock(gState.lock);
}

const char *runtime_status_string() {
    if (!gState.lock) return status_name(gState.status);
    IOLockLock(gState.lock);
    const LateBindStatus st = gState.status;
    IOLockUnlock(gState.lock);
    return status_name(st);
}

} // namespace garnet_latebind

#if GARNET_BOOTKC_LATEBIND
// BootKC late-binding builds exclude static GarnetPrimaryFramebuffer.cpp (which statically
// inherits IOFramebuffer from SystemKC IOGraphicsFamily). Provide zero-IOGraphicsFamily
// lifecycle hooks backing GarnetDriver/DCN/UserClient calls in this opt-in mode.
#include "GarnetPrimaryFramebuffer.hpp"

namespace {
volatile uint32_t gLatePrimaryActiveOtg = 4u;
volatile bool     gLateTransitionsBlocked = false;
} // anonymous namespace

void garnet_primary_fb_notify_driver_ready(GarnetDriver *) {}
void garnet_primary_fb_notify_sleep(GarnetDriver *, bool) {}
void garnet_primary_fb_notify_wake(GarnetDriver *) {}
void garnet_primary_fb_disarm_fams2_for_sleep(GarnetDriver *) {}
void garnet_primary_fb_disarm_fams2_for_fault() {}
void garnet_primary_fb_block_system_transitions(bool block) {
    __atomic_store_n(&gLateTransitionsBlocked, block, __ATOMIC_SEQ_CST);
}
void garnet_primary_fb_resume_system_transitions() {
    __atomic_store_n(&gLateTransitionsBlocked, false, __ATOMIC_SEQ_CST);
}
bool garnet_primary_fb_transitions_blocked() {
    return __atomic_load_n(&gLateTransitionsBlocked, __ATOMIC_SEQ_CST);
}
void garnet_primary_fb_drain_system_transitions() {}
uint32_t garnet_primary_fb_active_otg() {
    return __atomic_load_n(&gLatePrimaryActiveOtg, __ATOMIC_ACQUIRE);
}
bool garnet_primary_fb_hdr_state(uint32_t *refWhiteNitsOut) {
    if (refWhiteNitsOut) *refWhiteNitsOut = 0u;
    return false;
}
void garnet_primary_fb_notify_vbl(uint32_t) {}
void garnet_primary_fb_notify_hpd(uint32_t, bool, bool) {}
void garnet_primary_fb_notify_vbl_for_gpu(uint32_t, uint32_t) {}
void garnet_primary_fb_notify_hpd_for_gpu(uint32_t, uint32_t, bool, bool) {}
IOMemoryDescriptor *rdna4_scanout_descriptor(bool) { return nullptr; }
#endif // GARNET_BOOTKC_LATEBIND
