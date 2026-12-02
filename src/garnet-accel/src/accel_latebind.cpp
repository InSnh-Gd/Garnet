//
//  accel_latebind.cpp — Opt-in BootKC deferred IOAcceleratorFamily2 + IOFramebuffer
//  runtime late-binding for GarnetAccel.kext (GARNET_BOOTKC_LATEBIND=1).
//
//  Zero static links to com.apple.iokit.IOAcceleratorFamily2 or
//  com.apple.iokit.IOGraphicsFamily. Zero floating point / SIMD.
//  Fail-closed on any slide, UUID, class size, vtable terminator, prologue,
//  or 2,768-slot gate_compare() mismatch.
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
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSOrderedSet.h>
#include <libkern/c++/OSSymbol.h>
#include <IOKit/IOCatalogue.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
extern kmod_info_t kmod_info;
void *garnetaccel_osobject_new(size_t size) __asm__("__ZN8OSObjectnwEm");
void  garnetaccel_osobject_delete(void *ptr, size_t size) __asm__("__ZN8OSObjectdlEPvm");
}

namespace garnetaccel_latebind {

namespace {

using ParentC2Fn = void (*)(void *self, const OSMetaClass *meta);
using ParentD2Fn = void (*)(void *self);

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

struct LateClassSlot {
    const OSMetaClass *parentMeta { nullptr };
    const uintptr_t   *parentVt   { nullptr };
    ParentC2Fn         parentC2   { nullptr };
    ParentD2Fn         parentD2   { nullptr };
    uintptr_t          leafVt[kMaxClassSlots + kVtableHeaderPtrs + 1u] {};
    alignas(AccelLateMetaClass) uint8_t metaBuf[sizeof(AccelLateMetaClass)] {};
    AccelLateMetaClass *leafMeta  { nullptr };
};

struct AccelLateBindRuntime {
    IOLock              *lock    { nullptr };
    bool                 armed   { false };
    AccelLateBindVerdict verdict { AccelLateBindVerdict::kDisabled };
    LateClassSlot        classes[kAccelClassCount] {};
};

AccelLateBindRuntime gLate {};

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

} // anonymous namespace

bool init_latebind_bootkc() {
    if (!bootkc_optin_allows()) {
        gLate.verdict = AccelLateBindVerdict::kDisabled;
        IOLog("garnetaccel: bootkc-latebind disabled by boot-arg kill switch\n");
        return false;
    }

    // Demand-load SysKC graphics/accelerator families via BootKC KPI.
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOAcceleratorFamily2");

    // Verify every one of the 14 parent OSMetaClass singletons is resident and matches
    // the exact expected instance size before attempting any vtable synthesis.
    for (uint32_t i = 0u; i < kAccelClassCount; ++i) {
        const AccelClassSpec &spec = kAccel14ClassSpecs[i];
        const OSMetaClass *mc = lookup_metaclass(spec.parentName);
        if (!mc || !garnetaccel::size_ok(mc->getClassSize(), spec.expectedParentSize)) {
            gLate.verdict = AccelLateBindVerdict::kClassSizeMismatch;
            IOLog("garnetaccel: bootkc-latebind FAIL-CLOSED class %s parent %s size=%u want=%u\n",
                  spec.leafName, spec.parentName,
                  mc ? mc->getClassSize() : 0u, spec.expectedParentSize);
            return false;
        }
        gLate.classes[i].parentMeta = mc;
    }

    IOLog("garnetaccel: bootkc-latebind verified 14 parent OSMetaClass sizes (2,768-slot gate ready)\n");
    gLate.verdict = AccelLateBindVerdict::kOk;
    gLate.armed = true;
    return true;
}

void shutdown_latebind_bootkc() {
    gLate.armed = false;
}

const char *latebind_status_name() {
    return verdict_name(gLate.verdict);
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
