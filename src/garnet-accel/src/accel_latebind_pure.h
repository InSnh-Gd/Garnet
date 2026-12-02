//
//  accel_latebind_pure.h — Freestanding pure-integer 14-class / 2,768-slot
//  IOAcceleratorFamily2 + IOFramebuffer deferred late-binding gate for
//  GarnetAccel.kext (opt-in GARNET_BOOTKC_LATEBIND=1 / garnet-bootkc=1).
//
//  Reuses garnetaccel::gate_compare() so BootKC late-binding enforces 100%
//  parity with the AuxKC 14-class structural & vtable fingerprint gate.
//  Freestanding integer-only header (no IOKit, FP/SIMD, or heap allocation).
//
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "garnetaccel_pure.h"

namespace garnetaccel_latebind {

constexpr uint32_t kAccelClassCount        = 14u;
constexpr uint32_t kAccelTotalSlots25G332  = 2768u;
constexpr uint32_t kVtableHeaderPtrs       = 2u;
constexpr uint32_t kMaxClassSlots          = 400u;
constexpr uint64_t kKernelCanonicalMin     = 0xFFFFFF7F00000000ULL;
constexpr uint64_t kPageMask               = 0xFFFULL;

// Exact 2 non-virtual SysKC direct-call symbols required from IOAcceleratorFamily2.
constexpr char kSymInitConfigStructure[] =
    "__ZN22IOGraphicsAccelerator225initializeConfigStructureEv";
constexpr char kSymIOAccelTaskInit[] =
    "__ZN11IOAccelTask4initEP22IOGraphicsAccelerator2jPP16IORangeAllocator";

enum AccelOwnerFamily : uint8_t {
    kOwnerIOAccel2    = 0,
    kOwnerIOGraphics  = 1,
};

struct AccelClassSpec {
    const char      *leafName;
    const char      *parentName;
    const char      *parentMetaSym;
    const char      *parentVtableSym;
    const char      *parentC2Sym;
    const char      *parentD2Sym;
    uint32_t         expectedParentSize;
    uint32_t         expectedNSlots;
    uint32_t         expectedPureSlots;
    AccelOwnerFamily owner;
};

// Exact 14-class manifest matching src/garnet-accel/gates/leaves.py (2,768 total vtable slots).
constexpr AccelClassSpec kAccel14ClassSpecs[kAccelClassCount] = {
    { "GarnetAccelerator",      "IOGraphicsAccelerator2",
      "__ZN22IOGraphicsAccelerator210gMetaClassE", "__ZTV22IOGraphicsAccelerator2",
      "__ZN22IOGraphicsAccelerator2C2EPK11OSMetaClass", "__ZN22IOGraphicsAccelerator2D2Ev",
      0x0dd8u, 350u, 17u, kOwnerIOAccel2 },
    { "GarnetEventMachine",     "IOAccelEventMachineFast2",
      "__ZN24IOAccelEventMachineFast210gMetaClassE", "__ZTV24IOAccelEventMachineFast2",
      "__ZN24IOAccelEventMachineFast2C2EPK11OSMetaClass", "__ZN24IOAccelEventMachineFast2D2Ev",
      0x0d30u, 95u, 4u, kOwnerIOAccel2 },
    { "GarnetTask",             "IOAccelTask",
      "__ZN11IOAccelTask10gMetaClassE", "__ZTV11IOAccelTask",
      "__ZN11IOAccelTaskC2EPK11OSMetaClass", "__ZN11IOAccelTaskD2Ev",
      0x0258u, 51u, 0u, kOwnerIOAccel2 },
    { "GarnetDisplayMachine",   "IOAccelDisplayMachine",
      "__ZN21IOAccelDisplayMachine10gMetaClassE", "__ZTV21IOAccelDisplayMachine",
      "__ZN21IOAccelDisplayMachineC2EPK11OSMetaClass", "__ZN21IOAccelDisplayMachineD2Ev",
      0x0178u, 284u, 2u, kOwnerIOAccel2 },
    { "GarnetSysMemory",        "IOAccelSysMemory",
      "__ZN16IOAccelSysMemory10gMetaClassE", "__ZTV16IOAccelSysMemory",
      "__ZN16IOAccelSysMemoryC2EPK11OSMetaClass", "__ZN16IOAccelSysMemoryD2Ev",
      0x0198u, 66u, 0u, kOwnerIOAccel2 },
    { "GarnetMemoryMap",        "IOAccelMemoryMap",
      "__ZN16IOAccelMemoryMap10gMetaClassE", "__ZTV16IOAccelMemoryMap",
      "__ZN16IOAccelMemoryMapC2EPK11OSMetaClass", "__ZN16IOAccelMemoryMapD2Ev",
      0x0118u, 57u, 3u, kOwnerIOAccel2 },
    { "GarnetVidMemory",        "IOAccelVidMemory",
      "__ZN16IOAccelVidMemory10gMetaClassE", "__ZTV16IOAccelVidMemory",
      "__ZN16IOAccelVidMemoryC2EPK11OSMetaClass", "__ZN16IOAccelVidMemoryD2Ev",
      0x0110u, 69u, 3u, kOwnerIOAccel2 },
    { "GarnetResource",         "IOAccelResource2",
      "__ZN16IOAccelResource210gMetaClassE", "__ZTV16IOAccelResource2",
      "__ZN16IOAccelResource2C2EPK11OSMetaClass", "__ZN16IOAccelResource2D2Ev",
      0x0180u, 79u, 7u, kOwnerIOAccel2 },
    { "Garnet2DContext",        "IOAccel2DContext2",
      "__ZN17IOAccel2DContext210gMetaClassE", "__ZTV17IOAccel2DContext2",
      "__ZN17IOAccel2DContext2C2EPK11OSMetaClass", "__ZN17IOAccel2DContext2D2Ev",
      0x1100u, 368u, 2u, kOwnerIOAccel2 },
    { "GarnetSharedUserClient", "IOAccelSharedUserClient2",
      "__ZN24IOAccelSharedUserClient210gMetaClassE", "__ZTV24IOAccelSharedUserClient2",
      "__ZN24IOAccelSharedUserClient2C2EPK11OSMetaClass", "__ZN24IOAccelSharedUserClient2D2Ev",
      0x0168u, 308u, 0u, kOwnerIOAccel2 },
    { "GarnetCommandQueue",     "IOAccelCommandQueue",
      "__ZN19IOAccelCommandQueue10gMetaClassE", "__ZTV19IOAccelCommandQueue",
      "__ZN19IOAccelCommandQueueC2EPK11OSMetaClass", "__ZN19IOAccelCommandQueueD2Ev",
      0x06a8u, 337u, 0u, kOwnerIOAccel2 },
    { "GarnetDisplayPipe",      "IOAccelDisplayPipe",
      "__ZN18IOAccelDisplayPipe10gMetaClassE", "__ZTV18IOAccelDisplayPipe",
      "__ZN18IOAccelDisplayPipeC2EPK11OSMetaClass", "__ZN18IOAccelDisplayPipeD2Ev",
      0x0318u, 306u, 0u, kOwnerIOAccel2 },
    { "GarnetStatistics",       "IOAccelStatistics2",
      "__ZN18IOAccelStatistics210gMetaClassE", "__ZTV18IOAccelStatistics2",
      "__ZN18IOAccelStatistics2C2EPK11OSMetaClass", "__ZN18IOAccelStatistics2D2Ev",
      0x0068u, 48u, 0u, kOwnerIOAccel2 },
    { "GarnetFramebuffer",      "IOFramebuffer",
      "__ZN13IOFramebuffer10gMetaClassE", "__ZTV13IOFramebuffer",
      "__ZN13IOFramebufferC2EPK11OSMetaClass", "__ZN13IOFramebufferD2Ev",
      0x01d0u, 350u, 8u, kOwnerIOGraphics },
};

constexpr uint32_t sum_expected_slots() {
    uint32_t total = 0u;
    for (uint32_t i = 0u; i < kAccelClassCount; ++i) {
        total += kAccel14ClassSpecs[i].expectedNSlots;
    }
    return total;
}

static_assert(sum_expected_slots() == kAccelTotalSlots25G332,
              "14-class manifest slot total must equal 2,768");

enum class AccelLateBindVerdict : uint32_t {
    kOk = 0,
    kDisabled,
    kSlideMismatch,
    kUuidMismatch,
    kClassSizeMismatch,
    kVtableBadHeader,
    kVtableNullOrTruncated,
    kVtableExtended,
    kNonCanonicalSlot,
    kC2PrologueInvalid,
    kD2PrologueInvalid,
    kNonVirtualPrologueInvalid,
    kSynthBufferInvalid,
    kGateCompareFailed,
};

inline const char *verdict_name(AccelLateBindVerdict v) {
    switch (v) {
    case AccelLateBindVerdict::kOk:                        return "ok";
    case AccelLateBindVerdict::kDisabled:                  return "disabled";
    case AccelLateBindVerdict::kSlideMismatch:             return "slide-mismatch";
    case AccelLateBindVerdict::kUuidMismatch:              return "uuid-mismatch";
    case AccelLateBindVerdict::kClassSizeMismatch:         return "class-size-mismatch";
    case AccelLateBindVerdict::kVtableBadHeader:           return "vtable-bad-header";
    case AccelLateBindVerdict::kVtableNullOrTruncated:     return "vtable-null-or-truncated";
    case AccelLateBindVerdict::kVtableExtended:            return "vtable-extended";
    case AccelLateBindVerdict::kNonCanonicalSlot:          return "non-canonical-slot";
    case AccelLateBindVerdict::kC2PrologueInvalid:         return "c2-prologue-invalid";
    case AccelLateBindVerdict::kD2PrologueInvalid:         return "d2-prologue-invalid";
    case AccelLateBindVerdict::kNonVirtualPrologueInvalid: return "nonvirtual-prologue-invalid";
    case AccelLateBindVerdict::kSynthBufferInvalid:        return "synth-buffer-invalid";
    case AccelLateBindVerdict::kGateCompareFailed:         return "gate-compare-failed";
    }
    return "unknown";
}

// Opt-in activation honoring both garnet-aux=0 and garnet-bootkc=0 kill switches.
inline bool bootkc_accel_enabled(bool compiledLateBind, bool auxOn,
                                 bool bootkcArgPresent, uint32_t bootkcArgValue) {
    if (!auxOn) return false;
    if (bootkcArgPresent && bootkcArgValue == 0u) return false;
    return compiledLateBind || (bootkcArgPresent && bootkcArgValue != 0u);
}

inline bool valid_prologue(const uint8_t bytes[4], uint64_t addr, uint64_t textLo, uint64_t textHi) {
    if (!bytes || addr < kKernelCanonicalMin || textHi <= textLo || addr < textLo || addr >= textHi) {
        return false;
    }
    return bytes[0] == 0x55u && bytes[1] == 0x48u && bytes[2] == 0x89u && bytes[3] == 0xE5u;
}

struct ObservedClassBinding {
    uint32_t         liveClassSize  { 0u };
    const uintptr_t *liveVtWithHdr  { nullptr };
    uint64_t         c2Addr         { 0ULL };
    uint8_t          c2Prologue[4]  {};
    uint64_t         d2Addr         { 0ULL };
    uint8_t          d2Prologue[4]  {};
    uintptr_t       *synthVtWithHdr { nullptr };
    size_t           synthCapPtrs   { 0u };
    const uint16_t  *overrideSlots  { nullptr };
    const uintptr_t *overrideFns    { nullptr };
    uint32_t         numOverrides   { 0u };
};

struct NonVirtualFnCheck {
    uint64_t liveAddr    { 0ULL };
    uint8_t  prologue[4] {};
};

struct AccelLateBindReport {
    AccelLateBindVerdict verdict          { AccelLateBindVerdict::kOk };
    bool                 readyToRegister  { false };
    uint32_t             failingClassIdx  { 0u };
    uint32_t             failingSlot      { 0u };
    uint32_t             classesVerified  { 0u };
    uint32_t             totalSlotsChecked { 0u };
    garnetaccel::GateVerdict gateVerdict  { garnetaccel::kGateOk };
};

// Fail-closed 14-class / 2,768-slot structural verification + runtime vtable synthesis +
// garnetaccel::gate_compare() parity check. Any single failure sets readyToRegister = false.
inline AccelLateBindReport verify_and_synthesize_all_14_classes(
    bool slideVerified,
    bool uuidVerified,
    uint64_t accTextLo, uint64_t accTextHi,
    uint64_t gfxTextLo, uint64_t gfxTextHi,
    const NonVirtualFnCheck &initCfgFn,
    const NonVirtualFnCheck &taskInitFn,
    const ObservedClassBinding bindings[kAccelClassCount],
    uintptr_t ownTextLo, uintptr_t ownTextHi) {

    AccelLateBindReport rep {};
    if (!slideVerified) {
        rep.verdict = AccelLateBindVerdict::kSlideMismatch;
        return rep;
    }
    if (!uuidVerified) {
        rep.verdict = AccelLateBindVerdict::kUuidMismatch;
        return rep;
    }
    if (!valid_prologue(initCfgFn.prologue, initCfgFn.liveAddr, accTextLo, accTextHi) ||
        !valid_prologue(taskInitFn.prologue, taskInitFn.liveAddr, accTextLo, accTextHi)) {
        rep.verdict = AccelLateBindVerdict::kNonVirtualPrologueInvalid;
        return rep;
    }

    for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
        const AccelClassSpec &spec = kAccel14ClassSpecs[c];
        const ObservedClassBinding &obs = bindings[c];
        const uint64_t textLo = (spec.owner == kOwnerIOAccel2) ? accTextLo : gfxTextLo;
        const uint64_t textHi = (spec.owner == kOwnerIOAccel2) ? accTextHi : gfxTextHi;

        if (!garnetaccel::size_ok(obs.liveClassSize, spec.expectedParentSize)) {
            rep.verdict = AccelLateBindVerdict::kClassSizeMismatch;
            rep.failingClassIdx = c;
            return rep;
        }
        if (!valid_prologue(obs.c2Prologue, obs.c2Addr, textLo, textHi)) {
            rep.verdict = AccelLateBindVerdict::kC2PrologueInvalid;
            rep.failingClassIdx = c;
            return rep;
        }
        if (!valid_prologue(obs.d2Prologue, obs.d2Addr, textLo, textHi)) {
            rep.verdict = AccelLateBindVerdict::kD2PrologueInvalid;
            rep.failingClassIdx = c;
            return rep;
        }
        if (!obs.liveVtWithHdr || obs.liveVtWithHdr[0] != 0u || obs.liveVtWithHdr[1] != 0u) {
            rep.verdict = AccelLateBindVerdict::kVtableBadHeader;
            rep.failingClassIdx = c;
            return rep;
        }
        const uintptr_t *famSlots = obs.liveVtWithHdr + kVtableHeaderPtrs;
        for (uint32_t s = 0u; s < spec.expectedNSlots; ++s) {
            if (famSlots[s] == 0u) {
                rep.verdict = AccelLateBindVerdict::kVtableNullOrTruncated;
                rep.failingClassIdx = c;
                rep.failingSlot = s;
                return rep;
            }
            if (static_cast<uint64_t>(famSlots[s]) < kKernelCanonicalMin) {
                rep.verdict = AccelLateBindVerdict::kNonCanonicalSlot;
                rep.failingClassIdx = c;
                rep.failingSlot = s;
                return rep;
            }
        }
        if (famSlots[spec.expectedNSlots] != 0u) {
            rep.verdict = AccelLateBindVerdict::kVtableExtended;
            rep.failingClassIdx = c;
            rep.failingSlot = spec.expectedNSlots;
            return rep;
        }

        const size_t needPtrs = static_cast<size_t>(spec.expectedNSlots) + kVtableHeaderPtrs + 1u;
        if (!obs.synthVtWithHdr || obs.synthCapPtrs < needPtrs ||
            (obs.numOverrides > 0u && (!obs.overrideSlots || !obs.overrideFns))) {
            rep.verdict = AccelLateBindVerdict::kSynthBufferInvalid;
            rep.failingClassIdx = c;
            return rep;
        }

        // Clone parent vtable (header + slots) + trailing zero terminator, then patch overrides.
        memcpy(obs.synthVtWithHdr, obs.liveVtWithHdr,
               (static_cast<size_t>(spec.expectedNSlots) + kVtableHeaderPtrs) * sizeof(uintptr_t));
        obs.synthVtWithHdr[kVtableHeaderPtrs + spec.expectedNSlots] = 0u;
        for (uint32_t k = 0u; k < obs.numOverrides; ++k) {
            const uint16_t slot = obs.overrideSlots[k];
            if (slot >= spec.expectedNSlots) {
                rep.verdict = AccelLateBindVerdict::kGateCompareFailed;
                rep.failingClassIdx = c;
                rep.failingSlot = slot;
                return rep;
            }
            obs.synthVtWithHdr[kVtableHeaderPtrs + slot] = obs.overrideFns[k];
        }

        // Run the exact same garnetaccel::gate_compare() used by the AuxKC runtime layout gate.
        const garnetaccel::GateResult gr = garnetaccel::gate_compare(
            obs.synthVtWithHdr + kVtableHeaderPtrs,
            famSlots,
            spec.expectedNSlots,
            obs.overrideSlots,
            obs.numOverrides,
            ownTextLo,
            ownTextHi);
        if (gr.v != garnetaccel::kGateOk) {
            rep.verdict = AccelLateBindVerdict::kGateCompareFailed;
            rep.failingClassIdx = c;
            rep.failingSlot = gr.slot;
            rep.gateVerdict = gr.v;
            return rep;
        }

        rep.classesVerified += 1u;
        rep.totalSlotsChecked += gr.compared;
    }

    rep.verdict = AccelLateBindVerdict::kOk;
    rep.readyToRegister = (rep.classesVerified == kAccelClassCount) &&
                          (rep.totalSlotsChecked == kAccelTotalSlots25G332);
    return rep;
}

} // namespace garnetaccel_latebind
