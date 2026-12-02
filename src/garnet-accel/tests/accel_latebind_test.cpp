//
//  accel_latebind_test.cpp — Host ASan/UBSan test suite for the 14-class /
//  2,768-slot GarnetAccel BootKC late-binding gate (accel_latebind_pure.h).
//
#include "accel_latebind_pure.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

namespace {

int gPass = 0;
int gFail = 0;

void check(const char *name, bool cond) {
    if (cond) {
        ++gPass;
    } else {
        ++gFail;
        fprintf(stderr, "FAIL: %s\n", name);
    }
}

struct Fixture14 {
    static constexpr uint64_t  kAccTextLo = 0xFFFFFF7F9584E000ULL;
    static constexpr uint64_t  kAccTextHi = 0xFFFFFF7F9594E000ULL;
    static constexpr uint64_t  kGfxTextLo = 0xFFFFFF7F959CD000ULL;
    static constexpr uint64_t  kGfxTextHi = 0xFFFFFF7F95A4D000ULL;
    static constexpr uintptr_t kOwnLo     = static_cast<uintptr_t>(0xFFFFFF8006000000ULL);
    static constexpr uintptr_t kOwnHi     = static_cast<uintptr_t>(0xFFFFFF8006100000ULL);

    std::vector<uintptr_t> famVt[garnetaccel_latebind::kAccelClassCount];
    std::vector<uintptr_t> synthVt[garnetaccel_latebind::kAccelClassCount];
    uint16_t               ovrSlots[garnetaccel_latebind::kAccelClassCount][3];
    uintptr_t              ovrFns[garnetaccel_latebind::kAccelClassCount][3];
    garnetaccel_latebind::ObservedClassBinding bindings[garnetaccel_latebind::kAccelClassCount];
    garnetaccel_latebind::NonVirtualFnCheck initCfg {};
    garnetaccel_latebind::NonVirtualFnCheck taskInit {};

    Fixture14() {
        using namespace garnetaccel_latebind;
        const uint8_t goodPrologue[4] = { 0x55u, 0x48u, 0x89u, 0xE5u };

        initCfg.liveAddr = kAccTextLo + 0x1000ULL;
        memcpy(initCfg.prologue, goodPrologue, 4u);
        taskInit.liveAddr = kAccTextLo + 0x1800ULL;
        memcpy(taskInit.prologue, goodPrologue, 4u);

        for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
            const AccelClassSpec &spec = kAccel14ClassSpecs[c];
            const uint64_t tLo = (spec.owner == kOwnerIOAccel2) ? kAccTextLo : kGfxTextLo;
            famVt[c].assign(spec.expectedNSlots + kVtableHeaderPtrs + 1u, 0u);
            synthVt[c].assign(spec.expectedNSlots + kVtableHeaderPtrs + 1u, 0xDEADBEEFu);

            famVt[c][0] = 0u;
            famVt[c][1] = 0u;
            for (uint32_t s = 0u; s < spec.expectedNSlots; ++s) {
                famVt[c][kVtableHeaderPtrs + s] =
                    static_cast<uintptr_t>(tLo + 0x4000ULL + c * 0x2000ULL + s * 0x10ULL);
            }
            famVt[c][kVtableHeaderPtrs + spec.expectedNSlots] = 0u;

            ovrSlots[c][0] = 0u; // D1
            ovrSlots[c][1] = 1u; // D0
            ovrSlots[c][2] = 7u; // getMetaClass
            ovrFns[c][0] = kOwnLo + 0x100u + c * 0x40u;
            ovrFns[c][1] = kOwnLo + 0x110u + c * 0x40u;
            ovrFns[c][2] = kOwnLo + 0x120u + c * 0x40u;

            ObservedClassBinding &b = bindings[c];
            b.liveClassSize = spec.expectedParentSize;
            b.liveVtWithHdr = famVt[c].data();
            b.c2Addr = tLo + 0x2000ULL + c * 0x40ULL;
            memcpy(b.c2Prologue, goodPrologue, 4u);
            b.d2Addr = tLo + 0x2800ULL + c * 0x40ULL;
            memcpy(b.d2Prologue, goodPrologue, 4u);
            b.synthVtWithHdr = synthVt[c].data();
            b.synthCapPtrs = synthVt[c].size();
            b.overrideSlots = ovrSlots[c];
            b.overrideFns = ovrFns[c];
            b.numOverrides = 3u;
        }
    }

    garnetaccel_latebind::AccelLateBindReport run(bool slideOk = true, bool uuidOk = true) {
        return garnetaccel_latebind::verify_and_synthesize_all_14_classes(
            slideOk, uuidOk,
            kAccTextLo, kAccTextHi,
            kGfxTextLo, kGfxTextHi,
            initCfg, taskInit,
            bindings,
            kOwnLo, kOwnHi);
    }
};

} // anonymous namespace

int main() {
    using namespace garnetaccel_latebind;

    // 1. Kill-switch and opt-in activation matrix
    check("default AuxKC (compiled=0, no boot-arg) stays disabled",
          !bootkc_accel_enabled(false, true, false, 0u));
    check("garnet-aux=0 disables BootKC accel even when compiled=1",
          !bootkc_accel_enabled(true, false, false, 0u));
    check("garnet-bootkc=0 disables BootKC accel even when compiled=1 and auxOn=true",
          !bootkc_accel_enabled(true, true, true, 0u));
    check("compiled=1 + auxOn=true + no kill-switch activates BootKC accel",
          bootkc_accel_enabled(true, true, false, 0u));
    check("compiled=0 + auxOn=true + garnet-bootkc=1 opts into diagnostic check",
          bootkc_accel_enabled(false, true, true, 1u));

    // 2. Happy path: all 14 classes / 2,768 slots verified & synthesized
    {
        Fixture14 fx;
        const AccelLateBindReport rep = fx.run();
        check("all 14 classes / 2,768 slots pass gate_compare and set readyToRegister=true",
              rep.verdict == AccelLateBindVerdict::kOk
              && rep.readyToRegister
              && rep.classesVerified == 14u
              && rep.totalSlotsChecked == 2768u);
    }

    // 3. Planted negative controls (every single one must fail closed with readyToRegister=false)
    {
        Fixture14 fx;
        const AccelLateBindReport rep = fx.run(/*slideOk=*/false, /*uuidOk=*/true);
        check("planted negative: dual-anchor slide mismatch fails closed",
              rep.verdict == AccelLateBindVerdict::kSlideMismatch && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        const AccelLateBindReport rep = fx.run(/*slideOk=*/true, /*uuidOk=*/false);
        check("planted negative: live LC_UUID mismatch fails closed",
              rep.verdict == AccelLateBindVerdict::kUuidMismatch && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.bindings[0].liveClassSize += 8u; // GarnetAccelerator size shifted
        const AccelLateBindReport rep = fx.run();
        check("planted negative: GarnetAccelerator +8 byte class size shift fails closed",
              rep.verdict == AccelLateBindVerdict::kClassSizeMismatch
              && rep.failingClassIdx == 0u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.bindings[13].liveClassSize -= 8u; // GarnetFramebuffer size shifted
        const AccelLateBindReport rep = fx.run();
        check("planted negative: GarnetFramebuffer -8 byte class size shift fails closed",
              rep.verdict == AccelLateBindVerdict::kClassSizeMismatch
              && rep.failingClassIdx == 13u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        // Extend GarnetDisplayPipe (class 11) vtable past expected 306 slots
        fx.famVt[11][kVtableHeaderPtrs + 306u] = static_cast<uintptr_t>(Fixture14::kAccTextLo + 0x9990ULL);
        const AccelLateBindReport rep = fx.run();
        check("planted negative: GarnetDisplayPipe extended vtable fails closed",
              rep.verdict == AccelLateBindVerdict::kVtableExtended
              && rep.failingClassIdx == 11u && rep.failingSlot == 306u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        // Truncate Garnet2DContext (class 8) vtable
        fx.famVt[8][kVtableHeaderPtrs + 367u] = 0u;
        const AccelLateBindReport rep = fx.run();
        check("planted negative: Garnet2DContext truncated vtable fails closed",
              rep.verdict == AccelLateBindVerdict::kVtableNullOrTruncated
              && rep.failingClassIdx == 8u && rep.failingSlot == 367u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.famVt[3][1] = 0x1234u; // corrupt RTTI slot in Itanium header
        const AccelLateBindReport rep = fx.run();
        check("planted negative: corrupted Itanium vtable header fails closed",
              rep.verdict == AccelLateBindVerdict::kVtableBadHeader
              && rep.failingClassIdx == 3u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.bindings[5].c2Prologue[0] = 0x90u;
        const AccelLateBindReport rep = fx.run();
        check("planted negative: corrupted parent C2 prologue fails closed",
              rep.verdict == AccelLateBindVerdict::kC2PrologueInvalid
              && rep.failingClassIdx == 5u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.bindings[10].d2Addr = Fixture14::kAccTextHi + 0x100ULL;
        const AccelLateBindReport rep = fx.run();
        check("planted negative: parent D2 outside owning __TEXT fails closed",
              rep.verdict == AccelLateBindVerdict::kD2PrologueInvalid
              && rep.failingClassIdx == 10u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.taskInit.prologue[0] = 0xCCu;
        const AccelLateBindReport rep = fx.run();
        check("planted negative: IOAccelTask::init prologue mismatch fails closed",
              rep.verdict == AccelLateBindVerdict::kNonVirtualPrologueInvalid && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.ovrFns[11][2] = Fixture14::kOwnHi + 0x20u; // override outside own kext text
        const AccelLateBindReport rep = fx.run();
        check("planted negative: override pointer outside own kext text caught by gate_compare",
              rep.verdict == AccelLateBindVerdict::kGateCompareFailed
              && rep.failingClassIdx == 11u
              && rep.gateVerdict == garnetaccel::kGateOverrideOutside
              && !rep.readyToRegister);
    }

    printf("accel_latebind_test: %d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
