// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Behavioral host tests for the IOAccelDisplayPipe runtime pure helpers and
// template flows (native_disp_pure.h, native_disp_flow.h): adopt/arm birth
// sequence, slots 267/277/278/279 dispatch, resource slot 62 (0xC0),
// PCI admission, VBL stamping, MdCache lifecycle, mode-change exemption,
// reload tolerance, hang quarantine, and withdraw cleanup.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "GarnetMetalOps.h"
#include "amd/native_disp_flow.h"
#include "amd/native_disp_pure.h"

namespace {

using namespace rdna4disp;

struct Suite {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const char *label) {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    }
};

struct FakeKmem {
    struct Region {
        uint64_t base;
        std::vector<uint8_t> data;
    };
    std::vector<Region> regions;

    uint64_t alloc(uint64_t base, size_t len) {
        regions.push_back(Region{ base, std::vector<uint8_t>(len, 0u) });
        return base;
    }

    uint8_t *locate(uint64_t addr, size_t n) {
        for (auto &r : regions) {
            if (addr >= r.base && addr + n <= r.base + r.data.size()) {
                return r.data.data() + (addr - r.base);
            }
        }
        return nullptr;
    }

    template <typename T>
    bool rd(uint64_t a, T *o) {
        uint8_t *p = locate(a, sizeof(T));
        if (!p || !o) return false;
        std::memcpy(o, p, sizeof(T));
        return true;
    }

    template <typename T>
    bool wr(uint64_t a, T v) {
        uint8_t *p = locate(a, sizeof(T));
        if (!p) return false;
        std::memcpy(p, &v, sizeof(T));
        return true;
    }
};

struct MockEnv {
    FakeKmem mem {};
    bool latchOn = true;
    uint32_t factBits = 0u;
    bool isArmed = false;
    bool isHung = false;
    bool scanOwned = false;
    bool hasAccel = true;
    bool adoptBusy = false;
    bool requestProbeOk = true;
    bool publishCapsOk = true;
    bool probeInstallsPipe = true;
    bool probeNullPipe = false;
    bool vblEnabled = true;
    bool vblSampleOk = true;
    uint64_t vblPeriodNs = 16666667ull;
    uint64_t vblDelayNs = 1000000ull;
    uint64_t nowNs = 1000000000ull;
    uint64_t nowAbs = 1000000000ull;
    int32_t callerPid = 214;

    uint64_t accelAddr  = 0xFFFFFF8000100000ull;
    uint64_t dmAddr     = 0xFFFFFF8000110000ull;
    uint64_t emAddr     = 0xFFFFFF8000120000ull;
    uint64_t pipeAddr   = 0xFFFFFF8000130000ull;
    uint64_t fbAddr     = 0xFFFFFF8000140000ull;
    uint64_t txnAddr    = 0xFFFFFF8000150000ull;
    uint64_t planesAddr = 0xFFFFFF8000158000ull;
    uint64_t surfAddr   = 0xFFFFFF8000160000ull;
    uint64_t resAddr    = 0xFFFFFF8000170000ull;
    uint64_t dcAddr     = 0xFFFFFF8000178000ull;
    uint64_t smAddr     = 0xFFFFFF8000180000ull;
    uint64_t mdAddr     = 0xFFFFFF8000190000ull;
    uint64_t srcAddr    = 0xFFFFFF8000200000ull;

    uint64_t pipes[kMaxPipes] {};
    uint32_t nPipes = 0u;
    uint8_t standinBuf[kObjSize] {};
    uint8_t scratchBuf[kScratchBytes] {};
    uint8_t consoleBuf[64 * 8 * 4] {};
    uint32_t consoleW = 64u, consoleH = 8u, consoleStride = 64u * 4u;
    uint64_t consoleWrites = 0ull;

    CrashGuard guardSt {};
    ReloadWin reloadSt {};
    ModeChangeWin mcSt {};
    Ival ivlSt {};
    MdCache mdcSt {};

    std::unordered_map<uint64_t, const char *> classNames;
    uint32_t mdPrepareCount = 0u;
    uint32_t mdUnprepareCount = 0u;
    uint32_t requestProbeCalls = 0u;
    uint32_t publishCapsCalls = 0u;
    uint32_t armWrites = 0u;
    uint32_t disarms = 0u;
    uint32_t autoDisarms = 0u;
    uint32_t lastAutoCause = 0u;
    uint32_t vblWroteCount = 0u;
    uint32_t lastPerfReason = 0u;
    uint32_t scanSkippedSubmits = 0u;
    uint32_t nullPipeNotes = 0u;
    uint32_t forgotPipes = 0u;
    uint32_t modeChangeExempts = 0u;
    uint32_t reloadEvents = 0u;
    Res62Plan lastRes62Plan {};
    bool capsPublished = false;
    bool adopted = false;

    void setupDefaultObjects() {
        mem.alloc(accelAddr,  kAccelSize);
        mem.alloc(dmAddr,     0x200u);
        mem.alloc(emAddr,     kEmSize);
        mem.alloc(pipeAddr,   kPipeSize);
        mem.alloc(fbAddr,     0x100u);
        mem.alloc(txnAddr,    kTxnSize);
        mem.alloc(planesAddr, 0x100u);
        mem.alloc(surfAddr,   0x400u);
        mem.alloc(resAddr,    0x200u);
        mem.alloc(dcAddr,     0x100u);
        mem.alloc(smAddr,     0x200u);
        mem.alloc(mdAddr,     0x100u);
        mem.alloc(srcAddr,    sizeof(consoleBuf));

        // Accelerator positive-control config fields.
        mem.wr<uint64_t>(accelAddr + kAccelDm, dmAddr);
        mem.wr<uint64_t>(accelAddr + kAccelEm, emAddr);
        mem.wr<uint32_t>(accelAddr + kAccelCfgF0, 0x480000u);
        mem.wr<uint32_t>(accelAddr + kAccelCfgF4, 8u);
        mem.wr<uint8_t>(accelAddr + kAccelPipeGate, 0u);
        mem.wr<uint32_t>(dmAddr + kDmCount, 0u);
        mem.wr<uint64_t>(dmAddr + kDmPipes, 0ull);

        // Transaction -> plane0 IOSurface + IOAccelResource2 -> IOAccelSysMemory -> IOMemoryDescriptor.
        mem.wr<uint32_t>(txnAddr + kTxnStatus, 0u);
        mem.wr<uint64_t>(txnAddr + kTxnDirty, kDirtyPlane0);
        mem.wr<uint64_t>(txnAddr + kTxnPlanes, planesAddr);
        mem.wr<uint64_t>(planesAddr + kPlaneSurf, surfAddr);
        mem.wr<uint64_t>(planesAddr + kPlaneRes, resAddr);

        // BGRA8 64x8 surface matching console geometry.
        mem.wr<uint64_t>(surfAddr + kSurfW, consoleW);
        mem.wr<uint64_t>(surfAddr + kSurfH, consoleH);
        mem.wr<uint64_t>(surfAddr + kSurfBpr, consoleStride);
        mem.wr<uint16_t>(surfAddr + kSurfBpe, 4u);
        mem.wr<uint8_t>(surfAddr + kSurfElemW, 1u);
        mem.wr<uint64_t>(surfAddr + kSurfBase, 0ull);
        mem.wr<uint32_t>(surfAddr + kSurfFmt, kFmtBGRA);
        mem.wr<uint32_t>(surfAddr + kSurfPlanes, 0u);

        mem.wr<uint16_t>(resAddr + kResW, static_cast<uint16_t>(consoleW));
        mem.wr<uint16_t>(resAddr + kResH, static_cast<uint16_t>(consoleH));
        mem.wr<uint64_t>(resAddr + kResBpr, consoleStride);
        mem.wr<uint64_t>(resAddr + kResSysMem, smAddr);
        mem.wr<uint64_t>(resAddr + kResDc, dcAddr);
        mem.wr<uint8_t>(resAddr + kResShortcutFlag, 0u);
        mem.wr<uint64_t>(dcAddr + kDcSurf, surfAddr);

        mem.wr<uint8_t>(smAddr + kSmFlags, 0u);
        mem.wr<uint64_t>(smAddr + kSmLen, sizeof(consoleBuf));
        mem.wr<uint64_t>(smAddr + kSmMd, mdAddr);

        classNames[txnAddr]  = kTxnClass;
        classNames[pipeAddr] = "GarnetDisplayPipe";
        classNames[emAddr]   = "GarnetEventMachine";

        uint8_t *src = mem.locate(srcAddr, sizeof(consoleBuf));
        for (size_t i = 0u; i < sizeof(consoleBuf); ++i) {
            src[i] = static_cast<uint8_t>((i * 13u + 7u) & 0xFFu);
        }
    }

    uint64_t now_ns() { return nowNs; }
    bool rd8(uint64_t a, uint8_t *o)   { return mem.rd(a, o); }
    bool rd16(uint64_t a, uint16_t *o) { return mem.rd(a, o); }
    bool rd32(uint64_t a, uint32_t *o) { return mem.rd(a, o); }
    bool rd64(uint64_t a, uint64_t *o) { return mem.rd(a, o); }
    bool wr8(uint64_t a, uint8_t v)    { return mem.wr(a, v); }
    bool wr64(uint64_t a, uint64_t v)  { return mem.wr(a, v); }

    bool latch_on() { return latchOn; }
    uint32_t facts() { return factBits; }
    void facts_add(uint32_t bits) { factBits |= (bits & kNeedFacts); }
    bool known_pipe(uint64_t p) { return pipe_table_find(pipes, nPipes, p) >= 0; }
    bool armed() { return isArmed; }
    bool hung() { return isHung; }
    int32_t caller_pid() { return callerPid; }

    CrashGuard &guard() { return guardSt; }
    ReloadWin &rw() { return reloadSt; }
    ModeChangeWin &mc() { return mcSt; }
    Ival &ivl() { return ivlSt; }
    MdCache &mdc() { return mdcSt; }

    void note_autodisarm(uint32_t cause) { autoDisarms++; lastAutoCause = cause; }
    void clear_autodisarm() { lastAutoCause = 0u; }
    void note_reload(uint32_t) { reloadEvents++; }
    void note_mode_change_exempt() { modeChangeExempts++; }
    bool vbl_on() { return vblEnabled; }

    bool class_is(uint64_t obj, const char *name) {
        auto it = classNames.find(obj);
        return it != classNames.end() && std::strcmp(it->second, name) == 0;
    }

    bool class_derives(uint64_t obj, const char *name) {
        return class_is(obj, name);
    }

    bool vbl_sample(VblSample *s) {
        if (!vblSampleOk || !s) return false;
        s->nowAbs   = nowAbs;
        s->periodNs = vblPeriodNs;
        s->delayNs  = vblDelayNs;
        s->numer    = 1u;
        s->denom    = 1u;
        return true;
    }

    void note_vbl(uint32_t reason, const VblPlan &, uint64_t, uint64_t) {
        if (reason == kVblWrote) vblWroteCount++;
    }

    bool scan_active() { return scanOwned; }
    void note_scan_owned_submit() { scanSkippedSubmits++; }
    void note_null_pipe() { nullPipeNotes++; }
    void note_withdraw(bool) {}

    void forget_pipes() {
        isArmed = false;
        adopted = false;
        capsPublished = false;
        nPipes = 0u;
        for (uint32_t i = 0u; i < kMaxPipes; ++i) pipes[i] = 0ull;
        forgotPipes++;
    }

    bool console(ConsoleInfo *c) {
        c->width  = consoleW;
        c->height = consoleH;
        c->stride = consoleStride;
        c->bytes  = sizeof(consoleBuf);
        return true;
    }

    void note_source(const SourceLog &) {}

    uint32_t scratch_acquire(uint8_t **buf, uint32_t *cap) {
        *buf = scratchBuf;
        *cap = kScratchBytes;
        return 0u;
    }

    void scratch_release() {}

    bool src_read(uint64_t, uint64_t off, uint8_t *dst, uint64_t n) {
        uint8_t *p = mem.locate(srcAddr + off, static_cast<size_t>(n));
        if (!p) return false;
        std::memcpy(dst, p, static_cast<size_t>(n));
        return true;
    }

    bool console_write(uint64_t off, const uint8_t *src, uint64_t n) {
        if (off + n > sizeof(consoleBuf)) return false;
        std::memcpy(consoleBuf + off, src, static_cast<size_t>(n));
        consoleWrites++;
        return true;
    }

    void note_perform(uint32_t reason, uint64_t, uint64_t) {
        lastPerfReason = reason;
    }

    bool md_prepare(uint64_t a) {
        if (a != mdAddr) return false;
        mdPrepareCount++;
        return true;
    }

    void md_unprepare(uint64_t) { mdUnprepareCount++; }
    void note_md(uint32_t, uint64_t, uint64_t) {}

    uint8_t *standin(uint64_t pipe) {
        return known_pipe(pipe) ? standinBuf : nullptr;
    }

    void note_init_fb(uint64_t, uint64_t) {}

    bool adopt_begin() {
        if (adoptBusy) return false;
        adoptBusy = true;
        return true;
    }

    void adopt_end(uint32_t) { adoptBusy = false; }

    bool find_accel() { return hasAccel; }
    uint64_t accel_addr() { return hasAccel ? accelAddr : 0ull; }

    bool accel_layout_ok() {
        uint32_t f0 = 0u, f4 = 0u;
        uint8_t gate = 0xffu;
        return rd32(accelAddr + kAccelCfgF0, &f0) &&
               rd32(accelAddr + kAccelCfgF4, &f4) &&
               rd8(accelAddr + kAccelPipeGate, &gate) &&
               rdna4disp::accel_layout_ok(f0, f4, gate);
    }

    PipeProbe probe_pipe() {
        PipeProbe p {};
        p.accelOk = hasAccel;
        uint64_t dm = 0ull, pipe0 = 0ull, backAcc = 0ull, backDm = 0ull, backFb = 0ull;
        if (!rd64(accelAddr + kAccelDm, &dm) || !kptr_ok(dm)) return p;
        p.dmReadable = rd32(dm + kDmCount, &p.count);
        if (!p.dmReadable || p.count == 0u) return p;
        if (!rd64(dm + kDmPipes, &pipe0)) return p;
        if (pipe0 == 0ull) {
            p.nullPipe = true;
            return p;
        }
        p.havePipe  = kptr_ok(pipe0);
        p.classOurs = p.havePipe && class_is(pipe0, "GarnetDisplayPipe");
        p.traced    = p.havePipe && known_pipe(pipe0);
        p.backAccel = p.havePipe && rd64(pipe0 + kPipeAccel, &backAcc) && backAcc == accelAddr;
        p.backDm    = p.havePipe && rd64(pipe0 + kPipeDm, &backDm) && backDm == dm;
        p.backFb    = p.havePipe && rd64(pipe0 + kPipeFb, &backFb) && backFb == fbAddr;
        p.fbOurs    = p.backFb;
        return p;
    }

    bool request_probe() {
        requestProbeCalls++;
        if (!requestProbeOk) return false;
        // kNeedFacts MUST be set before requestProbe(1)!
        if (!facts_ok(factBits)) return false;
        if (probeNullPipe) {
            mem.wr<uint32_t>(dmAddr + kDmCount, 1u);
            mem.wr<uint64_t>(dmAddr + kDmPipes, 0ull);
            return true;
        }
        if (probeInstallsPipe) {
            pipes[0] = pipeAddr;
            nPipes = 1u;
            mem.wr<uint32_t>(dmAddr + kDmCount, 1u);
            mem.wr<uint64_t>(dmAddr + kDmPipes, pipeAddr);
            mem.wr<uint64_t>(pipeAddr + kPipeAccel, accelAddr);
            mem.wr<uint64_t>(pipeAddr + kPipeDm, dmAddr);
            mem.wr<uint64_t>(pipeAddr + kPipeFb, fbAddr);
        }
        return true;
    }

    bool publish_caps() {
        publishCapsCalls++;
        if (!publishCapsOk) return false;
        capsPublished = true;
        return true;
    }

    void record_adopted(const PipeProbe &) { adopted = true; }

    bool arm_write(uint8_t v) {
        if (!wr8(accelAddr + kAccelPipeGate, v)) return false;
        uint8_t back = 0xffu;
        if (!rd8(accelAddr + kAccelPipeGate, &back) || back != v) return false;
        isArmed = (v != 0u);
        armWrites++;
        return true;
    }

    void disarm() {
        isArmed = false;
        (void)wr8(accelAddr + kAccelPipeGate, 0u);
        disarms++;
    }

    void note_res62(const Res62Plan &p, bool, bool, bool, bool) {
        lastRes62Plan = p;
    }
};

void test_pure_helpers(Suite &s) {
    const OpsShape on = ops_shape(true);
    const OpsShape off = ops_shape(false);
    s.check(on.abi == GARNET_METAL_ABI && on.size == GARNET_METAL_OPS_V6 && on.dispFlags == GARNET_DISP_F_ON,
            "ops_shape(true) enables GARNET_DISP_F_ON");
    s.check(off.abi == GARNET_METAL_ABI && off.dispFlags == 0u,
            "ops_shape(false) clears dispFlags");

    s.check(fact_mask(false, 0x7Fu, kNeedFacts) == 0x7Fu, "fact_mask ignores disp bits when latch off");
    s.check(facts_ok(fact_mask(true, 0u, kNeedFacts)), "fact_mask ORs kNeedFacts when latch on");
    s.check(pci_admit(true, kNeedFacts) && !pci_admit(false, kNeedFacts) && !pci_admit(true, 0u),
            "pci_admit requires latch + kNeedFacts");
    const uint32_t fl = disp_flags(true, true, true, true, true, true, kAdHung);
    s.check((fl & (kFlagOn | kFlagAdopted | kFlagArmed | kFlagCaps | kFlagShortcut | kFlagBar0Wc | kFlagAutoDisarmed)) != 0u &&
            ((fl >> kFlagCauseShift) & 0xFFu) == kAdHung, "disp_flags encodes all bits and auto-disarm cause");

    // Bounds check edge cases.
    const BoundsIn good { 64u, 8u, 256u, 2048u, 64u, 8u, 256u, 2048u };
    const BoundsIn shortSrc { 64u, 8u, 256u, 512u, 64u, 8u, 256u, 2048u };
    const BoundsIn badGeom { 32u, 8u, 128u, 2048u, 64u, 8u, 256u, 2048u };
    s.check(bounds_check(good) == kBOk, "bounds_check accepts matching BGRA8 surface");
    s.check(bounds_check(shortSrc) == kBSrc, "bounds_check rejects short SysMemory");
    s.check(bounds_check(badGeom) == kBGeom, "bounds_check rejects mismatched width");

    // Res62 planner + shortcut bit-4 fail-closed guard.
    const Res62Plan okP = res62_plan(Res62In{ true, 4096u, true, 256u, true, false, true });
    s.check(okP.handled && okP.allocSize == 4096u && okP.bytesPerRow == 256u && okP.shortcut && !okP.shortcutRefused,
            "res62_plan allows shortcut when bit 4 clear");
    const Res62Plan b4P = res62_plan(Res62In{ true, 4096u, true, 256u, true, true, true });
    s.check(b4P.handled && !b4P.shortcut && b4P.shortcutRefused,
            "res62_plan refuses shortcut when SysMemory+0xc bit 4 set");

    // VBL math & stamp plan.
    const uint64_t p60 = vbl_period_ns(2000u, 5000u, 600000000ull);
    s.check(p60 == 16666666ull, "vbl_period_ns computes 60 Hz period");
    s.check(vbl_period_ns(2000u, 5000u, 1000ull) == 0ull, "vbl_period_ns rejects out-of-range period");
    const VblPlan vp = vbl_plan(1000000000ull, 1000000ull, 16666667ull, 1u, 1u);
    s.check(vp.ok && vp.t == 1001000000ull && vp.next == 1001000000ull + 16666667ull,
            "vbl_plan computes monotonic t and next");
}

void test_adopt_arm_and_hooks(Suite &s) {
    MockEnv env;
    env.setupDefaultObjects();

    // 1. Adopt flow: sets kNeedFacts BEFORE requestProbe(1), publishes caps, records pipe.
    const uint32_t stAdopt = adopt_flow(env);
    s.check(stAdopt == kOk, "adopt_flow succeeds");
    s.check(facts_ok(env.factBits), "adopt_flow enables RESOURCE|SYSMEMORY|VIDMEMORY");
    s.check(env.requestProbeCalls == 1u && env.publishCapsCalls == 1u && env.capsPublished && env.adopted,
            "adopt_flow calls requestProbe(1) and publishes IOAccelDisplayPipeCapabilities");

    // 2. Arm flow: sets accel+0xccf = 1 and verifies readback.
    const uint32_t stArm = arm_flow(env, 1ull);
    uint8_t gateByte = 0u;
    s.check(stArm == kOk && env.isArmed && env.rd8(env.accelAddr + kAccelPipeGate, &gateByte) && gateByte == 1u,
            "arm_flow enables +0xccf gate byte");

    // 3. pci_admit_flow.
    s.check(pci_admit_flow(env), "pci_admit_flow admits when latch and kNeedFacts active");

    // 4. Slot 267 (initFramebufferResource): returns stand-in and writes pipe+0x298 = 1.
    uint64_t ret = 0ull;
    const uint64_t args267[2] = { 0ull, env.resAddr };
    const int h267 = hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret);
    uint8_t activeByte = 0u;
    s.check(h267 == 1 && ret == static_cast<uint64_t>(reinterpret_cast<uintptr_t>(env.standinBuf)),
            "slot 267 returns stand-in object");
    s.check(env.rd8(env.pipeAddr + kPipeActive, &activeByte) && activeByte == 1u,
            "slot 267 sets pipe+0x298 active byte");
    s.check(standin_check(env.standinBuf) == 0u, "slot 267 fills stand-in flags");

    // 5. Slot 279 (submitTransaction): returns kWillPerform and prepares MD into MdCache.
    const uint64_t args279[1] = { env.txnAddr };
    const int h279 = hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret);
    s.check(h279 == 1 && ret == kWillPerform && env.mdPrepareCount == 1u && env.mdcSt.prepared == 1u,
            "slot 279 returns kWillPerform and prepares MD into MdCache");
    // Second submit hits MdCache without re-preparing.
    const int h279Hit = hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret);
    s.check(h279Hit == 1 && env.mdPrepareCount == 1u && env.mdcSt.hits == 1u,
            "slot 279 reuses prepared MD on cache hit");

    // 6. Slot 277 (performTransaction): blits all 8 rows to console and stamps VBL on txn.
    const uint64_t args277[1] = { env.txnAddr };
    const int h277 = hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args277, 1u, &ret);
    uint64_t vblT = 0ull, vblNext = 0ull;
    s.check(h277 == 1 && ret == 0ull && env.lastPerfReason == kPfCopied && env.consoleWrites == 8u,
            "slot 277 copies all 8 rows to console");
    s.check(env.vblWroteCount == 1u &&
            env.rd64(env.txnAddr + kTxnVblTime, &vblT) && vblT == env.nowAbs + env.vblDelayNs &&
            env.rd64(env.txnAddr + kTxnVblNext, &vblNext) && vblNext == vblT + env.vblPeriodNs,
            "slot 277 writes VBL timestamps into transaction");
    const uint8_t *src = env.mem.locate(env.srcAddr, sizeof(env.consoleBuf));
    s.check(std::memcmp(env.consoleBuf, src, sizeof(env.consoleBuf)) == 0,
            "slot 277 copied exact pixel bytes to console");

    // 7. Slot 278 (isTransactionComplete): returns 1.
    const uint64_t args278[1] = { env.txnAddr };
    const int h278 = hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipeAddr, args278, 1u, &ret);
    s.check(h278 == 1 && ret == 1ull, "slot 278 returns complete=1");

    // 8. Scanout-owned bypass on slots 279 and 277.
    env.scanOwned = true;
    const uint64_t writesBefore = env.consoleWrites;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.scanSkippedSubmits == 1u, "slot 279 skips submit prepare when scanout active");
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args277, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfScanOwned && env.consoleWrites == writesBefore,
            "slot 277 skips BAR0 blit when scanout active");
    env.scanOwned = false;

    // 9. Resource slot 62 (0xC0 display IOSurface): writes allocSize & bpr, honors bit-4 guard.
    const uint64_t out0Addr = 0xFFFFFF8000250000ull;
    const uint64_t out1Addr = 0xFFFFFF8000250008ull;
    env.mem.alloc(out0Addr, 0x100u);
    const uint64_t args62[2] = { out0Addr, out1Addr };
    const int h62 = res62_flow(env, env.resAddr, args62, 2u, &ret, true);
    uint64_t o0 = 0ull, o1 = 0ull;
    uint8_t scFlag = 0u;
    s.check(h62 == 1 && ret == 0ull && env.rd64(out0Addr, &o0) && env.rd64(out1Addr, &o1) &&
            o0 == sizeof(env.consoleBuf) && o1 == env.consoleStride,
            "res62_flow writes allocSize and bytesPerRow");
    s.check(env.rd8(env.resAddr + kResShortcutFlag, &scFlag) && (scFlag & kResShortcutBit) != 0u,
            "res62_flow sets prepared shortcut when bit 4 clear");
    env.mem.wr<uint8_t>(env.resAddr + kResShortcutFlag, 0u);
    env.mem.wr<uint8_t>(env.smAddr + kSmFlags, kSmBit4);
    s.check(res62_flow(env, env.resAddr, args62, 2u, &ret, true) == 1 && env.lastRes62Plan.shortcutRefused &&
            env.rd8(env.resAddr + kResShortcutFlag, &scFlag) && (scFlag & kResShortcutBit) == 0u,
            "res62_flow refuses shortcut when SysMemory+0xc bit 4 set");

    // 10. Mode-change one-shot exemption prevents slot-267 K3 crash-loop disarm.
    guard_reset(env.guardSt);
    mode_change_arm_flow(env);
    env.nowNs += 100000000ull;
    (void)hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret);
    s.check(env.isArmed && env.modeChangeExempts == 1u && env.guardSt.n == 0u,
            "mode_change exemption prevents slot 267 from incrementing crash guard");

    // 11. Reload window tolerates WindowServer close; outside reload window auto-disarms.
    reload_open_flow(env);
    s.check(!ws_client_closed_flow(env, true) && env.isArmed,
            "reload window tolerates WS client close");
    env.nowNs += kReloadWindowNs + 1000ull;
    s.check(!ws_client_closed_flow(env, false) && env.isArmed,
            "non-WS client close does not disarm");
    s.check(ws_client_closed_flow(env, true) && !env.isArmed && env.lastAutoCause == kAdWsClose,
            "WS close outside reload window auto-disarms");

    // 12. Re-arm, prepare MD, then hung_latched_flow disarms and leaks MD instead of unpreparing.
    s.check(arm_flow(env, 1ull) == kOk && env.isArmed, "re-arm succeeds before hang");
    (void)hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret);
    const uint32_t unprepBefore = env.mdUnprepareCount;
    env.isHung = true;
    s.check(hung_latched_flow(env) && !env.isArmed && env.lastAutoCause == kAdHung &&
            env.mdUnprepareCount == unprepBefore && env.mdcSt.leaked >= 1u,
            "hung_latched_flow disarms and leaks MdCache under HUNG");

    // 13. Withdraw cleanup disarms, releases MdCache, and forgets pipes when not hung.
    env.isHung = false;
    s.check(arm_flow(env, 1ull) == kOk, "re-arm succeeds after clearing mock hang");
    (void)hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret);
    const uint32_t unprepPreWithdraw = env.mdUnprepareCount;
    withdraw_flow(env);
    s.check(!env.isArmed && env.nPipes == 0u && env.mdUnprepareCount == unprepPreWithdraw + 1u,
            "withdraw_flow disarms, clears pipes, and releases MdCache");
}

void test_adopt_null_pipe_refusal(Suite &s) {
    MockEnv env;
    env.setupDefaultObjects();
    env.probeNullPipe = true;
    const uint32_t st = adopt_flow(env);
    s.check(st == kNullPipe && env.nullPipeNotes == 1u && !env.adopted,
            "adopt_flow fails closed with kNullPipe when family stores NULL pipe");
}

void test_crash_guard_same_pid_vs_restart_loop(Suite &s) {
    MockEnv env;
    env.setupDefaultObjects();
    s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk && env.isArmed,
            "adopt and arm before crash-guard check");

    uint64_t ret = 0ull;
    const uint64_t args267[2] = { 0ull, env.resAddr };

    // Six rapid slot-267 calls within 3 ms from the same live WindowServer PID
    // (virtual framebuffer probing at cold boot) must stay armed at n == 1.
    env.callerPid = 214;
    for (int i = 0; i < 6; ++i) {
        env.nowNs += 500000ull; // +0.5 ms
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret) == 1,
                "same-PID slot 267 handled");
    }
    s.check(env.isArmed && env.guardSt.n == 1u && env.autoDisarms == 0u,
            "same-PID slot 267 burst does not trip CrashGuard");

    // Two subsequent respawned WindowServer PIDs within kGuardWindowNs DO trip kAdGuard.
    env.callerPid = 290;
    env.nowNs += 2000000000ull; // +2 s
    (void)hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret);
    s.check(env.isArmed && env.guardSt.n == 2u,
            "second distinct WindowServer PID advances CrashGuard to 2");

    env.callerPid = 340;
    env.nowNs += 2000000000ull; // +2 s
    (void)hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret);
    s.check(!env.isArmed && env.guardSt.n == 3u && env.lastAutoCause == kAdGuard,
            "third distinct WindowServer PID within window trips kAdGuard auto-disarm");
}

}  // namespace

int main() {
    Suite s;
    test_pure_helpers(s);
    test_adopt_arm_and_hooks(s);
    test_adopt_null_pipe_refusal(s);
    test_crash_guard_same_pid_vs_restart_loop(s);
    std::printf("native_disp_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
