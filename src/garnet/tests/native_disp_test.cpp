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
    bool transitionBusy = false;
    uint32_t primaryPlaneFmt = kPlaneFmtARGB8888;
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
    uint64_t pipe2Addr  = 0xFFFFFF8000138000ull;
    uint64_t fbAddr     = 0xFFFFFF8000140000ull;
    uint64_t fb2Addr    = 0xFFFFFF8000148000ull;
    uint64_t txnAddr    = 0xFFFFFF8000150000ull;
    uint64_t txn2Addr   = 0xFFFFFF8000154000ull;
    uint64_t planesAddr = 0xFFFFFF8000158000ull;
    uint64_t surfAddr   = 0xFFFFFF8000160000ull;
    uint64_t resAddr    = 0xFFFFFF8000170000ull;
    uint64_t dcAddr     = 0xFFFFFF8000178000ull;
    uint64_t smAddr     = 0xFFFFFF8000180000ull;
    uint64_t mdAddr     = 0xFFFFFF8000190000ull;
    uint64_t srcAddr    = 0xFFFFFF8000200000ull;

    uint64_t pipes[kMaxPipes] {};
    uint32_t nPipes = 0u;
    PipeFbMap pipeMap {};
    PipeFbMap probedMap {};
    bool secondaryPublished = false;
    bool probeInstallsSecondPipe = false;
    bool probeDupFb = false;
    bool probeStaleLinks = false;
    uint32_t staleLinksRetriesLeft = 0u;
    uint32_t hangOnRetryCount = 0u;
    uint32_t adoptRetryWaits = 0u;
    uint32_t adoptRetryNotes = 0u;
    uint32_t lastAdoptRetryCount = 0u;
    uint32_t lastAdoptRetryVerdict = 0u;
    uint64_t vblPeriodNs2 = 8333333ull; // 120 Hz secondary pipe
    uint64_t vblDelayNs2 = 500000ull;
    uint8_t standinBuf[kMaxPipes][kObjSize] {};
    uint8_t scratchBuf[kScratchBytes] {};
    uint8_t consoleBuf[64 * 8 * 4] {};
    uint8_t secBuf[64 * 8 * 4] {};
    uint32_t consoleW = 64u, consoleH = 8u, consoleStride = 64u * 4u;
    uint64_t consoleWrites = 0ull;
    uint64_t secWrites = 0ull;

    CrashGuard guardSt {};
    WsRearmState wsRearmSt {};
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
    uint32_t softDisarms = 0u;
    uint32_t clearPipesActiveCalls = 0u;
    uint32_t releaseScanoutCalls = 0u;
    uint32_t accelUnavailCalls = 0u;
    uint32_t wsRearmNotes = 0u;
    uint32_t autoDisarms = 0u;
    uint32_t lastAutoCause = 0u;
    const char *publishedAutoCause = nullptr;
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
        mem.alloc(pipe2Addr,  kPipeSize);
        mem.alloc(fbAddr,     0x100u);
        mem.alloc(fb2Addr,    0x100u);
        mem.alloc(txnAddr,    kTxnSize);
        mem.alloc(txn2Addr,   kTxnSize);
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
        mem.wr<uint32_t>(txn2Addr + kTxnStatus, 0u);
        mem.wr<uint64_t>(txn2Addr + kTxnDirty, kDirtyPlane0);
        mem.wr<uint64_t>(txn2Addr + kTxnPlanes, planesAddr);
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

        classNames[txnAddr]   = kTxnClass;
        classNames[txn2Addr]  = kTxnClass;
        classNames[pipeAddr]  = "GarnetDisplayPipe";
        classNames[pipe2Addr] = "GarnetDisplayPipe";
        classNames[emAddr]    = "GarnetEventMachine";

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
    WsRearmState &ws_rearm() { return wsRearmSt; }
    ReloadWin &rw() { return reloadSt; }
    ModeChangeWin &mc() { return mcSt; }
    Ival &ivl() { return ivlSt; }
    MdCache &mdc() { return mdcSt; }

    void note_autodisarm(uint32_t cause) {
        autoDisarms++;
        lastAutoCause = cause;
        publishedAutoCause = auto_cause_name(cause);
    }
    void clear_autodisarm() {
        lastAutoCause = 0u;
        publishedAutoCause = auto_cause_name(kAdNone);
    }
    void note_ws_rearm(uint32_t) { wsRearmNotes++; }
    void disarm_soft() {
        isArmed = false;
        softDisarms++;
    }
    void clear_pipes_active() {
        clearPipesActiveCalls++;
        for (uint32_t i = 0u; i < nPipes && i < kMaxPipes; ++i) {
            if (kptr_ok(pipes[i])) (void)wr8(pipes[i] + kPipeActive, 0u);
        }
    }
    void release_scanout() {
        if (scanOwned) {
            scanOwned = false;
            releaseScanoutCalls++;
        }
    }
    void notify_accel_unavailable() { accelUnavailCalls++; }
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

    bool vbl_sample(uint64_t pipe, VblSample *s) {
        if (!vblSampleOk || !s) return false;
        const uint32_t dispIdx = pipe_map_disp_index(pipeMap, pipe);
        s->nowAbs   = nowAbs;
        s->periodNs = (dispIdx == 0u) ? vblPeriodNs : vblPeriodNs2;
        s->delayNs  = (dispIdx == 0u) ? vblDelayNs  : vblDelayNs2;
        s->numer    = 1u;
        s->denom    = 1u;
        return true;
    }

    void note_vbl(uint32_t reason, const VblPlan &, uint64_t, uint64_t) {
        if (reason == kVblWrote) vblWroteCount++;
    }

    bool scan_active(uint64_t pipe) {
        return pipe_map_disp_index(pipeMap, pipe) == 0u ? scanOwned : false;
    }
    bool transition_busy(uint64_t pipe) {
        return pipe_map_disp_index(pipeMap, pipe) == 0u ? transitionBusy : false;
    }
    uint32_t plane_format(uint64_t pipe) {
        return pipe_map_disp_index(pipeMap, pipe) == 0u ? primaryPlaneFmt : kPlaneFmtARGB8888;
    }
    void note_scan_owned_submit() { scanSkippedSubmits++; }
    uint64_t submittedSurface = 0u, submittedResource = 0u;
    bool note_display_source(uint64_t pipe, uint64_t surf, uint64_t res, uint64_t md) {
        if (pipe == pipeAddr) {
            submittedSurface = surf;
            submittedResource = res;
        }
        return sharedBacking && md == mdAddr;
    }
    bool sharedBacking = false, mdPreparedWritable = false, mdCompletedWritable = false;
    void note_null_pipe() { nullPipeNotes++; }
    void note_withdraw(bool) {}

    void forget_pipes() {
        isArmed = false;
        adopted = false;
        capsPublished = false;
        nPipes = 0u;
        pipeMap = PipeFbMap {};
        for (uint32_t i = 0u; i < kMaxPipes; ++i) pipes[i] = 0ull;
        forgotPipes++;
    }

    bool console(uint64_t pipe, ConsoleInfo *c) {
        (void)pipe;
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

    bool console_write(uint64_t pipe, uint64_t off, const uint8_t *src, uint64_t n) {
        if (pipe_map_disp_index(pipeMap, pipe) != 0u) {
            if (off + n > sizeof(secBuf)) return false;
            std::memcpy(secBuf + off, src, static_cast<size_t>(n));
            secWrites++;
            return true;
        }
        if (off + n > sizeof(consoleBuf)) return false;
        std::memcpy(consoleBuf + off, src, static_cast<size_t>(n));
        consoleWrites++;
        return true;
    }

    void note_perform(uint32_t reason, uint64_t, uint64_t) {
        lastPerfReason = reason;
    }

    bool md_prepare(uint64_t a, bool writable) {
        if (a != mdAddr) return false;
        mdPrepareCount++;
        mdPreparedWritable = writable;
        return true;
    }

    void md_unprepare(uint64_t, bool writable) { mdUnprepareCount++; mdCompletedWritable = writable; }
    void note_md(uint32_t, uint64_t, uint64_t) {}

    uint8_t *standin(uint64_t pipe) {
        const int idx = pipe_table_find(pipes, nPipes, pipe);
        return idx >= 0 ? standinBuf[idx] : nullptr;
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
        probedMap = PipeFbMap {};
        p.accelOk = hasAccel;
        uint64_t dm = 0ull;
        if (!rd64(accelAddr + kAccelDm, &dm) || !kptr_ok(dm)) return p;
        p.dmReadable = rd32(dm + kDmCount, &p.count);
        p.maxPipes = secondaryPublished ? 2u : 1u;
        if (!p.dmReadable || p.count == 0u) return p;

        bool allHave = true, allClass = true, allTraced = true;
        bool allAcc = true, allDm = true, allFb = true;
        const uint32_t inspect = (p.count > kMaxPipes) ? kMaxPipes : p.count;
        for (uint32_t i = 0u; i < inspect; ++i) {
            uint64_t pp = 0ull, backAcc = 0ull, backDm = 0ull, backFb = 0ull;
            if (!rd64(dm + kDmPipes + static_cast<uint64_t>(i) * 8ull, &pp)) {
                allHave = false;
                continue;
            }
            if (pp == 0ull) {
                p.nullPipe = true;
                allHave = false;
                continue;
            }
            if (!kptr_ok(pp)) {
                allHave = false;
                continue;
            }
            const bool cOk = class_is(pp, "GarnetDisplayPipe");
            const bool trOk = known_pipe(pp);
            const bool linksOk = rd64(pp + kPipeAccel, &backAcc) &&
                                 rd64(pp + kPipeDm, &backDm) &&
                                 rd64(pp + kPipeFb, &backFb);
            const bool aOk = linksOk && backAcc == accelAddr;
            const bool dOk = linksOk && backDm == dm;
            uint32_t dispIdx = 0u;
            bool fOk = false;
            if (linksOk && backFb != 0ull) {
                if (pipe_map_has_fb(probedMap, backFb)) p.dupFb = true;
                if (backFb == fbAddr) {
                    fOk = true;
                    dispIdx = 0u;
                } else if (secondaryPublished && backFb == fb2Addr) {
                    fOk = true;
                    dispIdx = 1u;
                }
            }
            allClass  = allClass  && cOk;
            allTraced = allTraced && trOk;
            allAcc    = allAcc    && aOk;
            allDm     = allDm     && dOk;
            allFb     = allFb     && fOk;
            if (cOk && trOk && aOk && dOk && fOk &&
                pipe_map_insert(probedMap, pp, backFb, dispIdx, dispIdx)) {
                ++p.verifiedCount;
            }
        }
        p.havePipe  = allHave;
        p.classOurs = allHave && allClass;
        p.traced    = allHave && allTraced;
        p.backAccel = allHave && allAcc;
        p.backDm    = allHave && allDm;
        p.backFb    = allHave && allFb;
        p.fbOurs    = allHave && allFb;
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
            mem.wr<uint64_t>(pipeAddr + kPipeFb,
                             (probeStaleLinks && !probeInstallsSecondPipe) ? 0ull : fbAddr);
            if (probeInstallsSecondPipe) {
                pipes[1] = pipe2Addr;
                nPipes = 2u;
                mem.wr<uint32_t>(dmAddr + kDmCount, 2u);
                mem.wr<uint64_t>(dmAddr + kDmPipes + 8ull, pipe2Addr);
                mem.wr<uint64_t>(pipe2Addr + kPipeAccel, accelAddr);
                mem.wr<uint64_t>(pipe2Addr + kPipeDm, dmAddr);
                const uint64_t fb2 = probeDupFb ? fbAddr : fb2Addr;
                mem.wr<uint64_t>(pipe2Addr + kPipeFb, probeStaleLinks ? 0ull : fb2);
            }
        }
        return true;
    }

    bool adopt_retry_wait() {
        if (isHung) return false;
        adoptRetryWaits++;
        nowNs += static_cast<uint64_t>(kAdoptMismatchRetrySliceMs) * 1000000ull;
        if (hangOnRetryCount != 0u && adoptRetryWaits >= hangOnRetryCount) {
            isHung = true;
            return false;
        }
        if (probeStaleLinks && staleLinksRetriesLeft > 0u) {
            --staleLinksRetriesLeft;
            if (staleLinksRetriesLeft == 0u) {
                mem.wr<uint64_t>(pipeAddr + kPipeFb, fbAddr);
                if (probeInstallsSecondPipe) {
                    mem.wr<uint64_t>(pipe2Addr + kPipeFb, probeDupFb ? fbAddr : fb2Addr);
                }
            }
        }
        return true;
    }

    void note_adopt_retry(uint32_t retries, uint32_t verdict, const PipeProbe &) {
        adoptRetryNotes++;
        lastAdoptRetryCount = retries;
        lastAdoptRetryVerdict = verdict;
    }

    bool publish_caps() {
        publishCapsCalls++;
        if (!publishCapsOk) return false;
        capsPublished = true;
        return true;
    }

    void record_adopted(const PipeProbe &) {
        pipeMap = probedMap;
        adopted = true;
    }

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
    s.check(on.abi == GARNET_METAL_ABI && on.size == GARNET_METAL_OPS_V7 && on.dispFlags == GARNET_DISP_F_ON,
            "ops_shape(true) enables GARNET_DISP_F_ON");
    s.check(off.abi == GARNET_METAL_ABI && off.dispFlags == 0u,
            "ops_shape(false) clears dispFlags");

    s.check((kNeedFacts & GARNET_FACT_MEMORYMAP) != 0u && kNeedFacts == 0xFu,
            "kNeedFacts includes GARNET_FACT_MEMORYMAP (0xF)");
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

    // VBL math & stamp plan: actual_host_time (t) is the last completed VBL (<= nowAbs)
    // and next is the upcoming VBL (t + periodAbs > nowAbs).
    const uint64_t p60 = vbl_period_ns(2000u, 5000u, 600000000ull);
    s.check(p60 == 16666666ull, "vbl_period_ns computes 60 Hz period");
    s.check(vbl_period_ns(2000u, 5000u, 1000ull) == 0ull, "vbl_period_ns rejects out-of-range period");
    const VblPlan vp = vbl_plan(1000000000ull, 1000000ull, 16666667ull, 1u, 1u);
    s.check(vp.ok && vp.t == 1000000000ull + 1000000ull - 16666667ull &&
            vp.t <= 1000000000ull && vp.next == 1001000000ull &&
            vp.next == vp.t + 16666667ull && vp.periodAbs == 16666667ull,
            "vbl_plan computes completed t <= nowAbs and upcoming next == t + periodAbs");
    const VblPlan vpZero = vbl_plan(1000000000ull, 0ull, 16666667ull, 1u, 1u);
    s.check(vpZero.ok && vpZero.t == 1000000000ull && vpZero.next == 1000000000ull + 16666667ull,
            "vbl_plan at exact VBL boundary (delay=0) reports t == nowAbs and next == nowAbs + period");
    const VblPlan vpFull = vbl_plan(1000000000ull, 16666667ull, 16666667ull, 1u, 1u);
    s.check(vpFull.ok && vpFull.t == 1000000000ull && vpFull.next == 1000000000ull + 16666667ull,
            "vbl_plan with delay == period reports t == nowAbs and next == nowAbs + period");
    s.check(!vbl_plan(1000000000ull, 16666668ull, 16666667ull, 1u, 1u).ok,
            "vbl_plan rejects delayNs > periodNs");
    s.check(!vbl_plan(5000000ull, 1000000ull, 16666667ull, 1u, 1u).ok,
            "vbl_plan rejects uint64 underflow when nowAbs + delay < period");
    const VblPlan vpScaled = vbl_plan(1000000000ull, 2000000ull, 16000000ull, 2u, 1u);
    s.check(vpScaled.ok && vpScaled.periodAbs == 8000000ull &&
            vpScaled.t == 993000000ull && vpScaled.t <= 1000000000ull &&
            vpScaled.next == 1001000000ull && vpScaled.next - vpScaled.t == vpScaled.periodAbs,
            "vbl_plan handles non-1:1 timebase scaling cleanly");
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
    s.check(h267 == 1 && ret == static_cast<uint64_t>(reinterpret_cast<uintptr_t>(env.standinBuf[0])),
            "slot 267 returns stand-in object");
    s.check(env.rd8(env.pipeAddr + kPipeActive, &activeByte) && activeByte == 1u,
            "slot 267 sets pipe+0x298 active byte");
    s.check(standin_check(env.standinBuf[0]) == 0u, "slot 267 fills stand-in flags");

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
            env.rd64(env.txnAddr + kTxnVblTime, &vblT) &&
            vblT == env.nowAbs + env.vblDelayNs - env.vblPeriodNs && vblT <= env.nowAbs &&
            env.rd64(env.txnAddr + kTxnVblNext, &vblNext) &&
            vblNext == env.nowAbs + env.vblDelayNs && vblNext == vblT + env.vblPeriodNs,
            "slot 277 writes completed VBL timestamp <= nowAbs and upcoming next into transaction");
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
    env.submittedSurface = env.submittedResource = 0u;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.scanSkippedSubmits == 1u, "slot 279 skips submit prepare when scanout active");
    s.check(env.submittedSurface == env.surfAddr && env.submittedResource == env.resAddr &&
            env.mdPrepareCount == 1u, "scan-owned transaction still identifies the actual primary plane");
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args277, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfScanOwned && env.consoleWrites == writesBefore,
            "slot 277 skips BAR0 blit when scanout active");
    env.scanOwned = false;
    mdc_teardown(env);
    s.check(!env.mdCompletedWritable, "ordinary DisplayPipe cache completes its read-only wire");
    env.sharedBacking = true;
    s.check(submit_prepare(env, env.pipeAddr, env.txnAddr) == kMdFilled && env.mdPreparedWritable,
            "tracked shared backing is wired bidirectionally before DisplayPipe reads it");
    mdc_teardown(env);
    s.check(env.mdCompletedWritable, "tracked shared backing completes its original writable wire");
    (void)submit_prepare(env, env.pipeAddr, env.txnAddr);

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

    // 11. Reload window tolerates WindowServer close without consuming re-arm budget;
    // outside reload window, bounded re-arm handles 2 respawns and 3rd close auto-disarms.
    reload_open_flow(env);
    s.check(!ws_client_closed_flow(env, true) && env.isArmed && env.wsRearmSt.count == 0u,
            "reload window tolerates WS client close without consuming re-arm budget");
    env.nowNs += kReloadWindowNs + 1000ull;
    s.check(!ws_client_closed_flow(env, false) && env.isArmed && env.wsRearmSt.count == 0u,
            "non-WS client close does not disarm or consume re-arm budget");
    // Exhaust bounded re-arm budget (2 respawns), then verify 3rd close auto-disarms + notifies FB.
    for (uint32_t r = 0u; r < kWsRearmBudget; ++r) {
        s.check(!ws_client_closed_flow(env, true) && !env.isArmed && ws_rearm_pending(env.wsRearmSt) &&
                env.wsRearmSt.count == r + 1u && env.accelUnavailCalls == 0u,
                "WS close within budget enters re-arm pending without auto-disarm");
        env.callerPid = 300 + static_cast<int32_t>(r);
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret) == 1 &&
                env.isArmed && !ws_rearm_pending(env.wsRearmSt),
                "respawned WS slot 267 cleanly re-arms DisplayPipe");
    }
    s.check(ws_client_closed_flow(env, true) && !env.isArmed && env.lastAutoCause == kAdWsClose &&
            env.accelUnavailCalls == 1u &&
            std::strcmp(env.publishedAutoCause, auto_cause_name(kAdWsClose)) == 0,
            "WS close after budget exhaustion auto-disarms and triggers accel-unavailable fallback");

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

void test_multipipe_adopt_present_and_vbl(Suite &s) {
    // 1. Single-display refuses 2 pipes when no secondary nub is published (zero regression).
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.secondaryPublished = false;
        env.probeInstallsSecondPipe = true;
        const uint32_t st = adopt_flow(env);
        s.check(st == kPipeMismatch && !env.adopted,
                "single-display (maxPipes=1) refuses 2 pipes with kPipeMismatch");
    }

    // 2. Duplicate FB across two pipes is rejected fail-closed even when secondary nub is published.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.secondaryPublished = true;
        env.probeInstallsSecondPipe = true;
        env.probeDupFb = true;
        const uint32_t st = adopt_flow(env);
        s.check(st == kPipeMismatch && !env.adopted,
                "duplicate FB across pipes rejected with kPipeMismatch");
    }

    // 3. Boot single-pipe -> publish secondary nub -> refresh_pipes_flow -> independent presents & VBLs.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "initial primary pipe adopt + arm succeeds");
        s.check(env.pipeMap.count == 1u && pipe_map_disp_index(env.pipeMap, env.pipeAddr) == 0u,
                "primary pipe mapped to dispIndex 0");

        env.secondaryPublished = true;
        env.probeInstallsSecondPipe = true;
        s.check(refresh_pipes_flow(env) == kOk, "refresh_pipes_flow adopts newly attached secondary pipe");
        s.check(env.pipeMap.count == 2u &&
                pipe_map_disp_index(env.pipeMap, env.pipeAddr) == 0u &&
                pipe_map_disp_index(env.pipeMap, env.pipe2Addr) == 1u,
                "pipeMap routes pipe0 -> dispIndex 0 and pipe1 -> dispIndex 1");

        // Slot 267 on secondary pipe returns distinct stand-in buffer.
        uint64_t ret = 0ull;
        const uint64_t args267[2] = { 0ull, env.resAddr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipe2Addr, args267, 2u, &ret) == 1 &&
                ret == static_cast<uint64_t>(reinterpret_cast<uintptr_t>(env.standinBuf[1])),
                "slot 267 on secondary pipe returns dedicated stand-in slot");

        // Primary native scanout blocks pipe0 presents, but secondary pipe1 still presents cleanly!
        env.scanOwned = true;
        const uint64_t args279Pri[1] = { env.txnAddr };
        const uint64_t args279Sec[1] = { env.txn2Addr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279Pri, 1u, &ret) == 1 &&
                env.scanSkippedSubmits == 1u,
                "primary scanout skips pipe0 submit");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipe2Addr, args279Sec, 1u, &ret) == 1 &&
                ret == kWillPerform && env.mdPrepareCount == 1u,
                "secondary pipe1 submits and prepares MD even while primary scanout is owned");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, args279Sec, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfCopied && env.secWrites == 8u && env.consoleWrites == 0u,
                "secondary pipe1 copies 8 rows into secondary buffer without touching primary console");

        // Verify per-pipe VBL periods: pipe1 got 120 Hz (vblPeriodNs2), pipe0 gets 60 Hz (vblPeriodNs).
        uint64_t t2 = 0ull, next2 = 0ull;
        s.check(env.rd64(env.txn2Addr + kTxnVblTime, &t2) &&
                t2 == env.nowAbs + env.vblDelayNs2 - env.vblPeriodNs2 && t2 <= env.nowAbs &&
                env.rd64(env.txn2Addr + kTxnVblNext, &next2) &&
                next2 == env.nowAbs + env.vblDelayNs2 && next2 == t2 + env.vblPeriodNs2,
                "secondary pipe1 stamps its own completed 120 Hz VBL timing");

        env.scanOwned = false;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279Pri, 1u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279Pri, 1u, &ret) == 1 &&
                env.consoleWrites == 8u,
                "primary pipe0 presents cleanly into console buffer");
        uint64_t t1 = 0ull, next1 = 0ull;
        s.check(env.rd64(env.txnAddr + kTxnVblTime, &t1) &&
                t1 == env.nowAbs + env.vblDelayNs - env.vblPeriodNs && t1 <= env.nowAbs &&
                env.rd64(env.txnAddr + kTxnVblNext, &next1) &&
                next1 == env.nowAbs + env.vblDelayNs && next1 == t1 + env.vblPeriodNs,
                "primary pipe0 stamps its own completed 60 Hz VBL timing");
    }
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
    uint8_t gateAfterGuard = 0xffu;
    s.check(!env.isArmed && env.guardSt.n == 3u && env.lastAutoCause == kAdGuard &&
            env.rd8(env.accelAddr + kAccelPipeGate, &gateAfterGuard) && gateAfterGuard == 0u &&
            env.accelUnavailCalls == 1u &&
            env.publishedAutoCause != nullptr &&
            std::strcmp(env.publishedAutoCause, auto_cause_name(kAdGuard)) == 0,
            "third distinct WindowServer PID within window trips kAdGuard auto-disarm and notifies FB");
}

void test_bounded_ws_rearm_and_fallback(Suite &s) {
    // 1. Pure re-arm budget policy checks.
    static_assert(kWsRearmBudget == 2u, "WS respawn re-arm budget must be 2");
    s.check(ws_close_can_rearm(0u, false) && ws_close_can_rearm(1u, false) &&
            !ws_close_can_rearm(2u, false) && !ws_close_can_rearm(0u, true),
            "ws_close_can_rearm enforces budget=2 and refuses hung GPU");
    s.check(std::strcmp(auto_cause_name(kAdNone), "none") == 0,
            "auto_cause_name(kAdNone) returns canonical \"none\"");

    // 2. Full 2-respawn recovery + 3rd-crash permanent auto-disarm with scanout release,
    // pipe+kPipeActive clearing, MdCache teardown, guard reset, and Garnet,AutoDisarmCause sync.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk &&
                env.publishedAutoCause != nullptr &&
                std::strcmp(env.publishedAutoCause, "none") == 0,
                "initial birth-arm publishes Garnet,AutoDisarmCause = none");

        uint64_t ret = 0ull;
        const uint64_t args267[2] = { 0ull, env.resAddr };
        const uint64_t args279[1] = { env.txnAddr };
        env.callerPid = 200;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret) == 1,
                "initial WS #0 registers pipe and prepares MD");
        env.scanOwned = true;

        // Crash #1 (budget 0 -> 1): soft-disarms, keeps +0xccf=1, releases scanout, clears pipe+kPipeActive/guard/MdCache.
        const uint32_t unprepBefore = env.mdUnprepareCount;
        s.check(!ws_client_closed_flow(env, true), "WS crash #1 consumes bounded re-arm instead of auto-disarm");
        auto permDisarm = [&]() {
            return !env.isHung && env.adopted && !env.isArmed && !ws_rearm_pending(env.wsRearmSt);
        };
        uint8_t gateByte = 0u, activeByte = 1u;
        s.check(!env.isArmed && ws_rearm_pending(env.wsRearmSt) && env.wsRearmSt.count == 1u &&
                !permDisarm() &&
                env.rd8(env.accelAddr + kAccelPipeGate, &gateByte) && gateByte == 1u &&
                env.rd8(env.pipeAddr + kPipeActive, &activeByte) && activeByte == 0u &&
                !env.scanOwned && env.releaseScanoutCalls == 1u &&
                env.mdUnprepareCount == unprepBefore + 1u &&
                env.guardSt.n == 0u && env.guardSt.lastPid == 0 &&
                env.accelUnavailCalls == 0u &&
                std::strcmp(env.publishedAutoCause, "none") == 0,
                "WS crash #1 cleanly resets pipe/scanout/guard/MD without triggering permanent disarm");

        // Stray performTransaction during pending window is cleanly skipped.
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfDisarmed,
                "late performTransaction while re-arm pending returns kPfDisarmed");

        // Respawn #1 calls slot 267 -> re-arms DisplayPipe and restores normal presentation.
        env.callerPid = 301;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret) == 1 &&
                env.isArmed && !ws_rearm_pending(env.wsRearmSt) &&
                env.rd8(env.pipeAddr + kPipeActive, &activeByte) && activeByte == 1u &&
                env.guardSt.n == 1u && env.guardSt.lastPid == 301 &&
                std::strcmp(env.publishedAutoCause, "none") == 0,
                "respawn #1 slot 267 re-arms DisplayPipe and keeps Garnet,AutoDisarmCause = none");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfCopied,
                "respawn #1 presents frames normally after re-arm");

        // Crash #2 (budget 1 -> 2) + Respawn #2 re-arms cleanly.
        env.scanOwned = true;
        s.check(!ws_client_closed_flow(env, true) && env.wsRearmSt.count == 2u &&
                !env.scanOwned && env.releaseScanoutCalls == 2u && env.accelUnavailCalls == 0u,
                "WS crash #2 consumes 2nd re-arm slot and releases scanout");
        env.callerPid = 401;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret) == 1 &&
                env.isArmed && !ws_rearm_pending(env.wsRearmSt) &&
                std::strcmp(env.publishedAutoCause, "none") == 0,
                "respawn #2 slot 267 re-arms DisplayPipe");

        // Crash #3 (count == 2 >= budget): permanent auto-disarm + +0xccf=0 + onAccelUnavailable().
        env.scanOwned = true;
        s.check(ws_client_closed_flow(env, true) && !env.isArmed && !ws_rearm_pending(env.wsRearmSt) &&
                permDisarm() &&
                env.rd8(env.accelAddr + kAccelPipeGate, &gateByte) && gateByte == 0u &&
                !env.scanOwned && env.releaseScanoutCalls == 3u &&
                env.lastAutoCause == kAdWsClose && env.accelUnavailCalls == 1u &&
                std::strcmp(env.publishedAutoCause, auto_cause_name(kAdWsClose)) == 0,
                "WS crash #3 exhausts budget, latches permanent disarm, disarms +0xccf, and invokes onAccelUnavailable");

        // Monotonicity: ws_rearm_count never resets on explicit arm_flow(1).
        s.check(arm_flow(env, 1ull) == kOk && env.wsRearmSt.count == 2u &&
                std::strcmp(env.publishedAutoCause, "none") == 0,
                "ws_rearm_count stays monotonic across manual arm_flow(1)");
    }

    // 3. Consecutive WS crashes BEFORE slot 267 still consume budget and auto-disarm on 3rd crash.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk, "setup crash-while-pending");
        s.check(!ws_client_closed_flow(env, true) && ws_rearm_pending(env.wsRearmSt) && env.wsRearmSt.count == 1u,
                "crash #1 enters pending");
        s.check(!ws_client_closed_flow(env, true) && ws_rearm_pending(env.wsRearmSt) && env.wsRearmSt.count == 2u,
                "crash #2 while still pending consumes 2nd re-arm slot");
        uint8_t gateByte = 0xffu;
        s.check(ws_client_closed_flow(env, true) && !ws_rearm_pending(env.wsRearmSt) &&
                env.rd8(env.accelAddr + kAccelPipeGate, &gateByte) && gateByte == 0u &&
                env.lastAutoCause == kAdWsClose && env.accelUnavailCalls == 1u,
                "crash #3 while pending auto-disarms +0xccf=0 and notifies FB");
    }

    // 4. HUNG latch while ws_rearm_pending immediately disarms +0xccf=0 and invokes onAccelUnavailable.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk, "setup hung-while-pending");
        s.check(!ws_client_closed_flow(env, true) && ws_rearm_pending(env.wsRearmSt),
                "crash #1 enters pending before HUNG");
        env.isHung = true;
        uint8_t gateByte = 0xffu;
        s.check(hung_latched_flow(env) && !env.isArmed && !ws_rearm_pending(env.wsRearmSt) &&
                env.rd8(env.accelAddr + kAccelPipeGate, &gateByte) && gateByte == 0u &&
                env.lastAutoCause == kAdHung && env.accelUnavailCalls == 1u &&
                std::strcmp(env.publishedAutoCause, auto_cause_name(kAdHung)) == 0,
                "hung_latched_flow disarms pending re-arm, publishes kAdHung, and invokes onAccelUnavailable");
        // Subsequent hung_latched_flow call is idempotent (no duplicate fallback).
        s.check(!hung_latched_flow(env) && env.accelUnavailCalls == 1u,
                "duplicate hung_latched_flow is idempotent");
    }
}

void test_format_conversion_and_transition_guard(Suite &s) {
    // 1. Exact pure integer BGRA8 <-> ARGB2101010 ('l10r') conversions.
    s.check(bgra8_to_l10r(0x00000000u) == 0x00000000u, "bgra8_to_l10r transparent black");
    s.check(bgra8_to_l10r(0xFF000000u) == 0xC0000000u,
            "bgra8_to_l10r opaque black maps to pure 10-bit black (0 red)");
    s.check(bgra8_to_l10r(0xFFFF0000u) == 0xFFF00000u, "bgra8_to_l10r pure red");
    s.check(bgra8_to_l10r(0xFF00FF00u) == 0xC00FFC00u, "bgra8_to_l10r pure green");
    s.check(bgra8_to_l10r(0xFF0000FFu) == 0xC00003FFu, "bgra8_to_l10r pure blue");
    s.check(bgra8_to_l10r(0xFFFFFFFFu) == 0xFFFFFFFFu, "bgra8_to_l10r pure white");
    s.check(bgra8_to_l10r(0xFF804020u) == ((3u << 30) | (0x202u << 20) | (0x101u << 10) | 0x080u),
            "bgra8_to_l10r bit-replicates mid-range RGB");

    s.check(l10r_to_bgra8(0x00000000u) == 0x00000000u, "l10r_to_bgra8 transparent black");
    s.check(l10r_to_bgra8(0xC0000000u) == 0xFF000000u, "l10r_to_bgra8 opaque black");
    s.check(l10r_to_bgra8(0xFFF00000u) == 0xFFFF0000u, "l10r_to_bgra8 pure red");
    s.check(l10r_to_bgra8(0xC00FFC00u) == 0xFF00FF00u, "l10r_to_bgra8 pure green");
    s.check(l10r_to_bgra8(0xC00003FFu) == 0xFF0000FFu, "l10r_to_bgra8 pure blue");
    s.check(l10r_to_bgra8(0xFFFFFFFFu) == 0xFFFFFFFFu, "l10r_to_bgra8 pure white");

    // 2. Format admission matrix (including pure-integer 'RGhA' fallback).
    s.check(copy_op_for_formats(kFmtBGRA, kPlaneFmtARGB8888) == kCopyRaw &&
            copy_op_for_formats(kFmtL10R, kPlaneFmtARGB2101010) == kCopyRaw &&
            copy_op_for_formats(kFmtBGRA, kPlaneFmtARGB2101010) == kCopyBgraToL10r &&
            copy_op_for_formats(kFmtL10R, kPlaneFmtARGB8888) == kCopyL10rToBgra &&
            copy_op_for_formats(kFmtRGhA, kPlaneFmtARGB8888) == kCopyRghaToBgra &&
            copy_op_for_formats(kFmtRGhA, kPlaneFmtARGB2101010) == kCopyRghaToL10r,
            "copy_op_for_formats routes BGRA, l10r, and RGhA onto 8-bit and 10-bit planes");
    s.check(copy_op_for_formats(kFmtBGRA, 0u) == kCopyReject &&
            copy_op_for_formats(kFmtBGRA, 14u) == kCopyReject &&
            copy_op_for_formats(0x77333072u, kPlaneFmtARGB2101010) == kCopyReject,
            "copy_op_for_formats fails closed on unknown plane or surface formats");
    s.check(source_admitted(0ull, 1u, kFmtRGhA, 8u, kPlaneFmtARGB8888) &&
            source_admitted(0ull, 1u, kFmtRGhA, 8u, kPlaneFmtARGB2101010) &&
            !source_admitted(0ull, 1u, kFmtRGhA, 4u, kPlaneFmtARGB2101010) &&
            !source_admitted(0ull, 1u, kFmtBGRA, 8u, kPlaneFmtARGB8888),
            "source_admitted enforces exact bpe=8 for RGhA and bpe=4 for BGRA/l10r");
    // Pure integer FP16 decoder edge cases (0.0, 0.5, 1.0, >1.0, negative, NaN, +Inf).
    s.check(fp16_to_unorm16(0x0000u) == 0u &&
            fp16_to_unorm16(0x8000u) == 0u &&
            fp16_to_unorm16(0xBC00u) == 0u &&
            fp16_to_unorm16(0x7E00u) == 0u &&
            fp16_to_unorm16(0x3800u) == 32768u &&
            fp16_to_unorm16(0x3C00u) == 65535u &&
            fp16_to_unorm16(0x4000u) == 65535u &&
            fp16_to_unorm16(0x7C00u) == 65535u,
            "fp16_to_unorm16 handles 0, -0, neg, NaN, 0.5, 1.0, 2.0, +Inf in pure integer");
    s.check(rgha_to_bgra8(0x3C00u, 0x0000u, 0x3800u, 0x3C00u) == 0xFFFF0080u &&
            rgha_to_l10r(0x3C00u, 0x0000u, 0x3C00u, 0x3C00u) == 0xFFF003FFu,
            "rgha_to_bgra8 and rgha_to_l10r pack exact channels");

    MockEnv env;
    env.setupDefaultObjects();
    s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
            "adopt and arm for format/transition tests");
    uint64_t ret = 0ull;
    const uint64_t args279[1] = { env.txnAddr };
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret) == 1,
            "submitTransaction prepares MD");

    auto fillPixels = [&](const uint32_t *pattern, size_t nPat) {
        uint8_t *src = env.mem.locate(env.srcAddr, sizeof(env.consoleBuf));
        const size_t totalPx = sizeof(env.consoleBuf) / 4u;
        for (size_t i = 0u; i < totalPx; ++i) {
            const uint32_t v = pattern[i % nPat];
            std::memcpy(src + i * 4u, &v, 4u);
        }
    };
    auto readConsolePx = [&](size_t idx) -> uint32_t {
        uint32_t v = 0u;
        std::memcpy(&v, env.consoleBuf + idx * 4u, 4u);
        return v;
    };

    // 3. BGRA8 source onto live 10-bit plane (fmt=10) converts in-place (0xFF000000 -> 0xC0000000).
    const uint32_t bgraPat[5] = { 0xFF000000u, 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu };
    const uint32_t l10rPat[5] = { 0xC0000000u, 0xFFF00000u, 0xC00FFC00u, 0xC00003FFu, 0xFFFFFFFFu };
    fillPixels(bgraPat, 5u);
    env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtBGRA);
    env.primaryPlaneFmt = kPlaneFmtARGB2101010;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied && env.consoleWrites == 8u,
            "BGRA8 onto fmt=10 plane succeeds via in-place conversion");
    bool convOk = true;
    for (size_t i = 0u; i < sizeof(env.consoleBuf) / 4u; ++i) {
        if (readConsolePx(i) != l10rPat[i % 5u]) { convOk = false; break; }
    }
    s.check(convOk, "BGRA8 -> ARGB2101010 wrote exact 10-bit black/R/G/B/white pixels");

    // 4. 'l10r' source onto live 10-bit plane (fmt=10) performs direct raw copy.
    fillPixels(l10rPat, 5u);
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtL10R);
    env.primaryPlaneFmt = kPlaneFmtARGB2101010;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied,
            "l10r onto fmt=10 plane succeeds via raw copy");
    s.check(std::memcmp(env.consoleBuf, env.mem.locate(env.srcAddr, sizeof(env.consoleBuf)),
                        sizeof(env.consoleBuf)) == 0,
            "l10r raw copy preserves exact 10-bit bytes");

    // 5. 'l10r' source onto live 8-bit plane (fmt=8) converts 10->8 in-place.
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    env.primaryPlaneFmt = kPlaneFmtARGB8888;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied,
            "l10r onto fmt=8 plane succeeds via 10->8 conversion");
    bool downOk = true;
    for (size_t i = 0u; i < sizeof(env.consoleBuf) / 4u; ++i) {
        if (readConsolePx(i) != bgraPat[i % 5u]) { downOk = false; break; }
    }
    s.check(downOk, "l10r -> BGRA8 wrote exact 8-bit black/R/G/B/white pixels");

    // 6. Active modeset/depth transition skips console_write (kPfTransition) while still stamping VBL.
    const uint64_t writesBefore = env.consoleWrites;
    const uint32_t vblsBefore = env.vblWroteCount;
    env.transitionBusy = true;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfTransition && env.consoleWrites == writesBefore &&
            env.vblWroteCount == vblsBefore + 1u,
            "transition_busy skips console writes while still stamping VBL");
    env.transitionBusy = false;

    // 7. Unknown plane format and unsupported source FourCC fail closed with kPfFormat.
    env.primaryPlaneFmt = 0u;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfFormat && env.consoleWrites == writesBefore,
            "unknown live plane format fails closed with kPfFormat");
    env.primaryPlaneFmt = kPlaneFmtARGB2101010;
    env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, 0x77333072u); // 'w30r'
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfFormat && env.consoleWrites == writesBefore,
            "unsupported source format ('w30r') fails closed with kPfFormat");
    // 'RGhA' with wrong bpe=4 fails closed with kPfFormat.
    env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtRGhA);
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfFormat && env.consoleWrites == writesBefore,
            "RGhA with mismatched bpe=4 fails closed with kPfFormat");

    // 8. Pure-integer 'RGhA' (bpe=8) fallback converts cleanly onto both 10-bit and 8-bit planes.
    const uint64_t rghaSrcAddr = 0xFFFFFF8000300000ull;
    const uint64_t rghaBpr = static_cast<uint64_t>(env.consoleW) * 8ull;
    const uint64_t rghaBytes = rghaBpr * static_cast<uint64_t>(env.consoleH);
    env.mem.alloc(rghaSrcAddr, rghaBytes);
    uint8_t *rghaSrc = env.mem.locate(rghaSrcAddr, rghaBytes);
    const uint16_t rghaPx[4] = { 0x3C00u, 0x0000u, 0x3C00u, 0x3C00u }; // R=1, G=0, B=1, A=1
    const size_t totalRghaPx = static_cast<size_t>(env.consoleW) * static_cast<size_t>(env.consoleH);
    for (size_t i = 0u; i < totalRghaPx; ++i) {
        std::memcpy(rghaSrc + i * 8u, rghaPx, 8u);
    }
    env.srcAddr = rghaSrcAddr;
    env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtRGhA);
    env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 8u);
    env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, rghaBpr);
    env.mem.wr<uint64_t>(env.resAddr + kResBpr, rghaBpr);
    env.mem.wr<uint64_t>(env.smAddr + kSmLen, rghaBytes);
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    env.primaryPlaneFmt = kPlaneFmtARGB2101010;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied && readConsolePx(0u) == 0xFFF003FFu &&
            readConsolePx(totalRghaPx - 1u) == 0xFFF003FFu,
            "RGhA (bpe=8) onto fmt=10 plane converts cleanly in pure integer");
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    env.primaryPlaneFmt = kPlaneFmtARGB8888;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied && readConsolePx(0u) == 0xFFFF00FFu &&
            readConsolePx(totalRghaPx - 1u) == 0xFFFF00FFu,
            "RGhA (bpe=8) onto fmt=8 plane converts cleanly in pure integer");
}

void test_adopt_mismatch_retry(Suite &s) {
    s.check(adopt_status_retryable(kPipeMismatch) &&
            !adopt_status_retryable(kNullPipe) &&
            !adopt_status_retryable(kPipeNotOurs) &&
            !adopt_status_retryable(kNoPipe) &&
            !adopt_status_retryable(kOk),
            "adopt_status_retryable selects only transient kPipeMismatch");

    // 1. Transient kPipeMismatch heals after 3 retries -> adopt_flow succeeds.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.probeStaleLinks = true;
        env.staleLinksRetriesLeft = 3u;
        const uint32_t st = adopt_flow(env);
        s.check(st == kOk && env.adopted && env.capsPublished &&
                env.adoptRetryWaits == 3u && env.adoptRetryNotes == 1u &&
                env.lastAdoptRetryCount == 3u && env.lastAdoptRetryVerdict == kOk,
                "adopt_flow recovers from transient kPipeMismatch after 3 bounded retries");
    }

    // 2. Transient kPipeMismatch on secondary pipe during refresh_pipes_flow heals on retry 2.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && env.adoptRetryWaits == 0u,
                "initial adopt succeeds without retry when links are already ready");
        env.secondaryPublished = true;
        env.probeInstallsSecondPipe = true;
        env.probeStaleLinks = true;
        env.staleLinksRetriesLeft = 2u;
        const uint32_t st = refresh_pipes_flow(env);
        s.check(st == kOk && env.pipeMap.count == 2u &&
                env.adoptRetryWaits == 2u && env.lastAdoptRetryVerdict == kOk,
                "refresh_pipes_flow recovers from transient secondary kPipeMismatch after 2 retries");
    }

    // 3. Permanent kPipeMismatch stays bounded by kAdoptMismatchMaxRetries / 1000 ms and fails closed.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.probeStaleLinks = true;
        env.staleLinksRetriesLeft = 0u; // never heals
        const uint64_t tStart = env.nowNs;
        const uint32_t st = adopt_flow(env);
        s.check(st == kPipeMismatch && !env.adopted && !env.capsPublished &&
                env.adoptRetryWaits == kAdoptMismatchMaxRetries &&
                env.lastAdoptRetryCount == kAdoptMismatchMaxRetries &&
                env.lastAdoptRetryVerdict == kPipeMismatch &&
                (env.nowNs - tStart) == static_cast<uint64_t>(kAdoptMismatchRetryMaxMs) * 1000000ull,
                "permanent kPipeMismatch exhausts bounded 1000 ms retry window and fails closed");
    }

    // 4. Hang latched during retry aborts immediately instead of spinning to 1000 ms.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.probeStaleLinks = true;
        env.staleLinksRetriesLeft = 0u;
        env.hangOnRetryCount = 2u;
        const uint32_t st = adopt_flow(env);
        s.check(st == kPipeMismatch && !env.adopted && env.adoptRetryWaits == 2u &&
                env.lastAdoptRetryCount == 1u && env.lastAdoptRetryVerdict == kPipeMismatch,
                "GPU hang mid-retry aborts adopt_flow retry loop immediately");
    }

    // 5. Non-retryable kNullPipe fails immediately with zero retry waits.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.probeNullPipe = true;
        const uint32_t st = adopt_flow(env);
        s.check(st == kNullPipe && env.adoptRetryWaits == 0u && env.adoptRetryNotes == 0u,
                "kNullPipe fails immediately without entering kPipeMismatch retry loop");
    }
}

void test_rgha_fallback_multidisplay_and_edge_values(Suite &s) {
    // 1. Direct pure-integer FP16 edge clamping: highlights >1.0, +Inf, negatives, -Inf, NaN, subnormals, mid-gray.
    s.check(fp16_to_unorm16(0x0000u) == 0u &&       // +0.0
            fp16_to_unorm16(0x8000u) == 0u &&       // -0.0
            fp16_to_unorm16(0xB800u) == 0u &&       // -0.5 -> clamp 0
            fp16_to_unorm16(0xC000u) == 0u &&       // -2.0 -> clamp 0
            fp16_to_unorm16(0xFC00u) == 0u &&       // -Inf -> clamp 0
            fp16_to_unorm16(0x7E00u) == 0u &&       // qNaN -> clamp 0
            fp16_to_unorm16(0x0001u) == 0u &&       // min subnormal -> 0
            fp16_to_unorm16(0x03FFu) == 0u &&       // max subnormal -> 0
            fp16_to_unorm16(0x3400u) == 16384u &&   // 0.25
            fp16_to_unorm16(0x3800u) == 32768u &&   // 0.50
            fp16_to_unorm16(0x3C00u) == 65535u &&   // 1.0
            fp16_to_unorm16(0x4000u) == 65535u &&   // 2.0 (EDR highlight) -> clamp max
            fp16_to_unorm16(0x4400u) == 65535u &&   // 4.0 (EDR highlight) -> clamp max
            fp16_to_unorm16(0x7C00u) == 65535u,     // +Inf -> clamp max
            "fp16_to_unorm16 handles EDR >1.0, +Inf, negatives, NaN, subnormals, and mid-gray");

    // Verify exact pixel conversions for mixed edge values on both 8-bpc BGRA8 and 10-bpc ARGB2101010.
    // Pixel A: R=2.0 (clamp max), G=0.5 (128/512), B=-0.5 (clamp 0), A=1.0 (255/3)
    s.check(rgha_to_bgra8(0x4000u, 0x3800u, 0xB800u, 0x3C00u) == 0xFFFF8000u &&
            rgha_to_l10r(0x4000u, 0x3800u, 0xB800u, 0x3C00u) == ((3u << 30) | (1023u << 20) | (512u << 10) | 0u),
            "rgha_to_{bgra8,l10r} clamps >1.0 highlights and negatives cleanly");
    // Pixel B: R=NaN (0), G=subnormal (0), B=0.25 (64/256), A=+Inf (255/3)
    s.check(rgha_to_bgra8(0x7E00u, 0x03FFu, 0x3400u, 0x7C00u) == 0xFF000040u &&
            rgha_to_l10r(0x7E00u, 0x03FFu, 0x3400u, 0x7C00u) == ((3u << 30) | (0u << 20) | (0u << 10) | 256u),
            "rgha_to_{bgra8,l10r} clamps NaN and subnormals to 0 and preserves 0.25");

    // 2. End-to-end disp:perform 'RGhA' simulation with non-trivial padded row pitch across:
    //    primary 8-bpc SDR -> primary 10-bpc -> Safe-Metal fallback (scanOwned=false) -> secondary 8-bpc display.
    MockEnv env;
    env.secondaryPublished = true;
    env.probeInstallsSecondPipe = true;
    env.setupDefaultObjects();
    s.check(adopt_flow(env) == kOk && env.pipeMap.count == 2u && arm_flow(env, 1ull) == kOk,
            "dual-display RGhA fallback simulation adopts and arms primary and secondary pipes");

    const uint64_t rghaSrcAddr = 0xFFFFFF8000380000ull;
    const uint64_t padBytes = 64ull; // non-trivial padded row pitch
    const uint64_t rghaBpr = static_cast<uint64_t>(env.consoleW) * 8ull + padBytes;
    const uint64_t rghaBytes = rghaBpr * static_cast<uint64_t>(env.consoleH);
    env.mem.alloc(rghaSrcAddr, rghaBytes);
    uint8_t *rghaSrc = env.mem.locate(rghaSrcAddr, rghaBytes);
    std::memset(rghaSrc, 0xAA, static_cast<size_t>(rghaBytes)); // poison padding bytes

    const uint16_t pxHighlight[4] = { 0x4000u, 0x3800u, 0xB800u, 0x3C00u }; // R=2.0, G=0.5, B=-0.5, A=1.0
    const uint16_t pxNanSub[4]    = { 0x7E00u, 0x03FFu, 0x3400u, 0x7C00u }; // R=NaN, G=sub, B=0.25, A=+Inf
    for (uint32_t y = 0u; y < env.consoleH; ++y) {
        uint8_t *row = rghaSrc + static_cast<uint64_t>(y) * rghaBpr;
        for (uint32_t x = 0u; x < env.consoleW; ++x) {
            const uint16_t *px = ((x + y) & 1u) == 0u ? pxHighlight : pxNanSub;
            std::memcpy(row + static_cast<size_t>(x) * 8u, px, 8u);
        }
    }

    env.srcAddr = rghaSrcAddr;
    env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtRGhA);
    env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 8u);
    env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, rghaBpr);
    env.mem.wr<uint64_t>(env.resAddr + kResBpr, rghaBpr);
    env.mem.wr<uint64_t>(env.smAddr + kSmLen, rghaBytes);

    auto readBufPx = [](const uint8_t *buf, uint32_t stride, uint32_t x, uint32_t y) -> uint32_t {
        uint32_t px = 0u;
        std::memcpy(&px, buf + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4u, 4u);
        return px;
    };

    const uint64_t args279[1] = { env.txnAddr };
    uint64_t ret = 0ull;

    // Submit once (slot 279) so the MD is prepared in MdCache before perform (slot 277).
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret) == 1,
            "submit prepares RGhA MD in MdCache for perform fallback");

    // 2a. Primary 8-bpc SDR (ARGB8888) with padded RGhA pitch
    env.scanOwned = false;
    env.primaryPlaneFmt = kPlaneFmtARGB8888;
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied &&
            readBufPx(env.consoleBuf, env.consoleStride, 0u, 0u) == 0xFFFF8000u &&
            readBufPx(env.consoleBuf, env.consoleStride, 1u, 0u) == 0xFF000040u &&
            readBufPx(env.consoleBuf, env.consoleStride, 0u, env.consoleH - 1u) == 0xFF000040u &&
            readBufPx(env.consoleBuf, env.consoleStride, env.consoleW - 1u, env.consoleH - 1u) == 0xFFFF8000u,
            "padded RGhA onto primary 8-bpc SDR converts edge pixels cleanly across rows");

    // 2b. Primary 10-bpc (ARGB2101010) with padded RGhA pitch
    env.primaryPlaneFmt = kPlaneFmtARGB2101010;
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    const uint32_t want10A = (3u << 30) | (1023u << 20) | (512u << 10) | 0u;
    const uint32_t want10B = (3u << 30) | (0u << 20) | (0u << 10) | 256u;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied &&
            readBufPx(env.consoleBuf, env.consoleStride, 0u, 0u) == want10A &&
            readBufPx(env.consoleBuf, env.consoleStride, 1u, 0u) == want10B &&
            readBufPx(env.consoleBuf, env.consoleStride, env.consoleW - 1u, env.consoleH - 1u) == want10A,
            "padded RGhA onto primary 10-bpc converts edge pixels cleanly across rows");

    // 2c. Secondary display (pipe2Addr, 8-bpc) presents RGhA independently even while primary scanOwned=true
    env.scanOwned = true;
    std::memset(env.secBuf, 0, sizeof(env.secBuf));
    const uint64_t secWritesBefore = env.secWrites;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied &&
            env.secWrites > secWritesBefore &&
            readBufPx(env.secBuf, env.consoleStride, 0u, 0u) == 0xFFFF8000u &&
            readBufPx(env.secBuf, env.consoleStride, 1u, 0u) == 0xFF000040u,
            "secondary 8-bpc display converts padded RGhA fallback even while primary is scanOwned");

    // 2d. Safe-Metal / scanout release fallback (scanOwned transitions true -> false on primary 8-bpc)
    env.scanOwned = false;
    env.primaryPlaneFmt = kPlaneFmtARGB8888;
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied &&
            readBufPx(env.consoleBuf, env.consoleStride, 0u, 0u) == 0xFFFF8000u,
            "Safe-Metal transition (scanOwned->false) resumes primary 8-bpc RGhA fallback cleanly");
}

void test_atomic_pipe_fb_map_fail_closed(Suite &s) {
    // Unmapped / empty PipeFbMap must fail closed to kInvalidDispIndex (never alias Display 0).
    PipeFbMap empty {};
    s.check(pipe_map_disp_index(empty, 0ull) == kInvalidDispIndex &&
            pipe_map_disp_index(empty, 0xFFFFFF8000130000ull) == kInvalidDispIndex,
            "pipe_map_disp_index fails closed to kInvalidDispIndex on empty map");

    AtomicPipeFbMap amap {};
    const uint64_t p0 = 0xFFFFFF8000130000ull;
    const uint64_t p1 = 0xFFFFFF8000131000ull;
    const uint64_t p2 = 0xFFFFFF8000132000ull;
    const uint64_t pUnknown = 0xFFFFFF8000139000ull;

    s.check(amap.lookup(0ull) == kInvalidDispIndex &&
            amap.lookup(p0) == kInvalidDispIndex &&
            amap.lookup(p2) == kInvalidDispIndex,
            "AtomicPipeFbMap empty lookup fails closed to kInvalidDispIndex");

    PipeFbMap m1 {};
    s.check(pipe_map_insert(m1, p0, 0xFFFFFF8000140000ull, 0u, 0u), "insert primary pipe");
    amap.commit(m1);
    s.check(amap.lookup(p0) == 0u &&
            amap.lookup(p1) == kInvalidDispIndex &&
            amap.lookup(p2) == kInvalidDispIndex,
            "AtomicPipeFbMap maps primary and rejects unmapped secondary pipes");

    // Atomic refresh from 1 -> 3 pipes (including offline slot 1 and active slot 2).
    PipeFbMap m3 {};
    s.check(pipe_map_insert(m3, p0, 0xFFFFFF8000140000ull, 0u, 0u) &&
            pipe_map_insert(m3, p1, 0xFFFFFF8000141000ull, 1u, 1u) &&
            pipe_map_insert(m3, p2, 0xFFFFFF8000142000ull, 2u, 2u),
            "insert 3-pipe map");
    amap.commit(m3);
    s.check(amap.lookup(p0) == 0u &&
            amap.lookup(p1) == 1u &&
            amap.lookup(p2) == 2u &&
            amap.lookup(pUnknown) == kInvalidDispIndex,
            "AtomicPipeFbMap preserves exact multi-head dispIndex and fails closed on unknown pipe");

    // Re-commit with updated OTG/FB still preserves exact mapping across double-buffer flips.
    amap.commit(m3);
    s.check(amap.lookup(p0) == 0u && amap.lookup(p1) == 1u && amap.lookup(p2) == 2u,
            "AtomicPipeFbMap repeated commits stay stable across buffer toggles");

    // Clear atomically reverts all lookups to kInvalidDispIndex (never 0u).
    amap.clear();
    s.check(amap.lookup(p0) == kInvalidDispIndex &&
            amap.lookup(p1) == kInvalidDispIndex &&
            amap.lookup(p2) == kInvalidDispIndex,
            "AtomicPipeFbMap clear fails closed to kInvalidDispIndex");
}

}  // namespace

int main() {
    Suite s;
    test_pure_helpers(s);
    test_adopt_arm_and_hooks(s);
    test_adopt_null_pipe_refusal(s);
    test_multipipe_adopt_present_and_vbl(s);
    test_crash_guard_same_pid_vs_restart_loop(s);
    test_bounded_ws_rearm_and_fallback(s);
    test_format_conversion_and_transition_guard(s);
    test_adopt_mismatch_retry(s);
    test_rgha_fallback_multidisplay_and_edge_values(s);
    test_atomic_pipe_fb_map_fail_closed(s);
    std::printf("native_disp_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
