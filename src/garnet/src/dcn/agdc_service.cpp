// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel AppleGraphicsDeviceControl (GarnetAGDC) publisher so GPUWrangler and
// CoreDisplay bind AMDGarnetPrimaryFramebuffer to GarnetDisplayPipe for CompositorMetal.

#include "agdc_service.hpp"
#include "agdc_types.h"
#include "dcn.hpp"
#include "dcn41_hdmi_auto.h"
#include "primary_fb_pure.h"
#include "../GarnetDisplayNub.hpp"
#include "../GarnetDriver.hpp"
#include "../GarnetDriverInternal.hpp"
#include "../amd/native_agdc_flow.h"
#include "../amd/native_disp.h"
#include "../amd/native_display_identity.h"
#include "../amd/rdna4_log.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSSymbol.h>
#include <sys/kauth.h>
#include <sys/proc.h>

extern "C" {
void proc_selfname(char *buf, int size);
void garnet_ioservice_c2(void *, const OSMetaClass *) __asm__("__ZN9IOServiceC2EPK11OSMetaClass");
void garnet_ioservice_d2(void *) __asm__("__ZN9IOServiceD2Ev");
}

#define AGDCLOG(fmt, ...) ::amdgpu::rdna4_logf("agdc: " fmt "\n", ##__VA_ARGS__)

namespace {

constexpr char kAgdcToken[] = "native-agdc";
constexpr uintptr_t kKernelHalf = 0xffffff7000000000ull;
constexpr unsigned kVtHdr = 2u;

using AgdcOpNewFn    = void *(*)(size_t);
using AgdcCtorFn     = void (*)(void *, const OSMetaClass *);
using AgdcD2Fn       = void (*)(void *);
using AgdcOpDeleteFn = void (*)(void *, size_t);

struct KernelAgdcMem {
    bool ptr_ok(uint64_t addr) const { return rdna4agdc::kptr_ok(addr); }
    bool read_bytes(uint64_t addr, void *dst, size_t len) const {
        if (!ptr_ok(addr) || !dst) return false;
        memcpy(dst, reinterpret_cast<const void *>(static_cast<uintptr_t>(addr)), len);
        return true;
    }
    bool read_u64(uint64_t addr, uint64_t *out) const {
        if (!ptr_ok(addr) || !out || (addr & 7u) != 0u) return false;
        *out = *reinterpret_cast<const uint64_t *>(static_cast<uintptr_t>(addr));
        return true;
    }
};

inline bool agdc_kptr(const void *p) { return reinterpret_cast<uintptr_t>(p) >= kKernelHalf; }

const char *agdc_class_name(const OSObject *obj) {
    if (!agdc_kptr(obj)) return "(not a kernel pointer)";
    const OSMetaClass *mc = obj->getMetaClass();
    return agdc_kptr(mc) ? mc->getClassName() : "(no metaclass)";
}

IOLock *gAgdcLock = nullptr;
inline IOLock *agdc_lock_get() {
    return __atomic_load_n(&gAgdcLock, __ATOMIC_ACQUIRE);
}
inline IOLock *agdc_lock_init() {
    IOLock *lk = agdc_lock_get();
    if (!lk) {
        IOLock *nl = IOLockAlloc();
        IOLock *expected = nullptr;
        if (nl && !__atomic_compare_exchange_n(&gAgdcLock, &expected, nl, false,
                                               __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
            IOLockFree(nl);
            lk = expected;
        } else {
            lk = nl;
        }
    }
    return lk;
}

volatile uint32_t gAgPublishBusy = 0u;

struct {
    volatile uint32_t published;
    uint32_t lastStatus, startOk;
    void **vtCopy;
    IOService *obj, *fb, *pci;
    AgdcD2Fn d2;
    AgdcOpDeleteFn opDelete;
    uint64_t regId;
    uint64_t calls, vendorInfo, gpuCap, linkCfg, portCaps, pipeCaps, other, badLen, logged;
    uint32_t cmdSeen[16];
    uint64_t cmdCount[16];
    rdna4fbprimary::AgdcUnknownRing unknownSeen;
} gAg {};

rdna4_agdc_port_state gAgPrimary {};

struct AgdcVrrSnap {
    bool valid;
    bool active;
    uint32_t minHz;
    uint32_t maxHz;
    char rangeText[32];
    char stateText[112];
};

AgdcVrrSnap gAgVrr {};

rdna4_agdc_port_state agdc_snapshot_primary_state() {
    rdna4_agdc_port_state ps {};
    IOLock *lk = agdc_lock_get();
    if (lk) IOLockLock(lk);
    ps = gAgPrimary;
    if (lk) IOLockUnlock(lk);
    return ps;
}

uint32_t agdc_read_req_u32(const unsigned long *in, unsigned long inLen,
                           const uint8_t *outBytes, size_t outLen) {
    if (in && agdc_kptr(in) && inLen >= 4u) {
        return rdna4_agdc_rd32(reinterpret_cast<const uint8_t *>(in), 0u);
    }
    if (outBytes && outLen >= 4u) {
        return rdna4_agdc_rd32(outBytes, 0u);
    }
    return 0u;
}

void agdc_build_port_states(const uint32_t dispIdx[RDNA4_AGDC_MAX_FB], uint32_t nfb,
                            rdna4_agdc_port_state out[RDNA4_AGDC_MAX_FB],
                            uint32_t *outMaxPipes) {
    const rdna4_agdc_port_state primary = agdc_snapshot_primary_state();
    const uint32_t slotCap = GarnetDisplayNub::slotCapacity();
    uint32_t maxPipes = (primary.valid && primary.max_pipes > 0u) ? primary.max_pipes : nfb;
    if (slotCap > maxPipes) maxPipes = slotCap;
    for (uint32_t i = 0u; i < nfb && i < RDNA4_AGDC_MAX_FB; ++i) {
        if (dispIdx[i] == 0u) {
            out[i] = primary;
        } else {
            rdna4_agdc_port_state sec {};
            const bool online = GarnetDisplayNub::onlineForIndex(dispIdx[i]);
            if (online && rdna4dcn::querySecondaryAgdcPortState(dispIdx[i], &sec) && sec.valid) {
                if (sec.max_pipes == 0u) sec.max_pipes = maxPipes;
                out[i] = sec;
            } else {
                sec = rdna4_agdc_port_state {};
                sec.valid              = 1u;
                sec.connected          = online ? 1u : 0u;
                sec.has_ddc            = online ? 1u : 0u;
                sec.h_positive         = 1u;
                sec.v_positive         = 1u;
                sec.pixel_encoding     = 0x0001u;
                sec.bits_per_component = 0x0002u;
                sec.colorimetry        = 0x0002u;
                sec.dynamic_range      = 0x0001u;
                sec.max_pipes          = maxPipes;
                out[i] = sec;
            }
        }
    }
    if (outMaxPipes) *outMaxPipes = maxPipes;
}

void agdc_apply_vrr_props(IOService *obj, const char *rangeText, const char *stateText,
                          uint32_t minHz, uint32_t maxHz, bool active) {
    if (!obj || !agdc_kptr(obj)) return;
    obj->setProperty("Garnet,VrrRangeHz", rangeText ? rangeText : "none");
    obj->setProperty("Garnet,VrrState", stateText ? stateText : "off");
    obj->setProperty("Garnet,VrrMinHz", static_cast<unsigned long long>(minHz), 32u);
    obj->setProperty("Garnet,VrrMaxHz", static_cast<unsigned long long>(maxHz), 32u);
    obj->setProperty("Garnet,VrrActive", active);
}

__attribute__((noinline))
void agdc_publish_unknown_seen(uint32_t cmd, const unsigned long *in,
                               unsigned long inLen, size_t outLen) {
    const uint8_t *inBytes =
        (in && agdc_kptr(in) && inLen > 0u) ? reinterpret_cast<const uint8_t *>(in) : nullptr;
    const size_t avail = inBytes ? static_cast<size_t>(inLen) : 0u;
    char buf[512];
    IOService *target = nullptr;
    IOLock *lk = agdc_lock_get();
    if (lk) IOLockLock(lk);
    rdna4fbprimary::agdcRecordUnknown(gAg.unknownSeen, cmd, static_cast<uint32_t>(inLen),
                                      static_cast<uint32_t>(outLen), inBytes, avail);
    rdna4fbprimary::formatAgdcSeen(gAg.unknownSeen, buf, sizeof(buf));
    target = gAg.obj;
    if (target && agdc_kptr(target)) target->retain();
    else target = nullptr;
    if (lk) IOLockUnlock(lk);
    if (target) {
        target->setProperty("Garnet,AgdcSeen", buf);
        target->release();
    }
}

void agdc_count_cmd(uint32_t cmd) {
    for (unsigned i = 0; i < 16u; ++i) {
        if (gAg.cmdCount[i] && gAg.cmdSeen[i] == cmd) {
            gAg.cmdCount[i]++;
            return;
        }
        if (!gAg.cmdCount[i]) {
            gAg.cmdSeen[i]  = cmd;
            gAg.cmdCount[i] = 1u;
            return;
        }
    }
}

__attribute__((noinline)) void agdc_endpoint(uint32_t *w, uint32_t *h) {
    uint32_t ha = 0u, va = 0u, ht = 0u, vt = 0u, hf = 0u, hs = 0u, vf = 0u, vs = 0u;
    uint64_t clk = 0ull;
    const bool haveRaster =
        rdna4dcn::liveRaster(&ha, &va, &ht, &vt, &hf, &hs, &vf, &vs, &clk) != 0u;
    uint64_t off = 0ull, len = 0ull;
    uint32_t cw = 0u, ch = 0u, row = 0u;
    (void)rdna4_console_region(&off, &len, &cw, &ch, &row);
    *w = rdna4_agdc_endpoint_dim(haveRaster ? ha : 0u, cw, 1920u);
    *h = rdna4_agdc_endpoint_dim(haveRaster ? va : 0u, ch, 1080u);
}

uint32_t agdc_live_raster(void *ctx, rdna4_agdc_raster *lr) {
    (void)ctx;
    return rdna4dcn::liveRaster(&lr->h_active, &lr->v_active, &lr->h_total, &lr->v_total,
                                &lr->h_front, &lr->h_sync, &lr->v_front, &lr->v_sync,
                                &lr->pixel_clock_hz);
}

__attribute__((noinline)) uint32_t agdc_link_config(uint8_t *out, size_t len, uint32_t fbIndex,
                                                    uint32_t lw, uint32_t lh,
                                                    const rdna4_agdc_port_state *ps) {
    rdna4_agdc_timing lt {};
    rdna4_agdc_link_timing(lw, lh, &agdc_live_raster, nullptr, &lt);
    const uint32_t kr = rdna4_agdc_fill_link_config_ex(out, len, fbIndex, &lt, ps) ? 0xe00002c2u : 0u;
    if (kr) gAg.badLen++;
    if (gAg.linkCfg == 1u) {
        AGDCLOG("LINKCFG fb=%u endpoint %ux%u pixelClock %llu blank %u/%u live=%u bpc=%#x dyn=%#x",
                fbIndex, lt.w, lt.h, static_cast<unsigned long long>(lt.pixel_clock),
                lt.h_blank, lt.v_blank, lt.live,
                (ps && ps->valid) ? static_cast<unsigned>(ps->bits_per_component) : 0x2u,
                (ps && ps->valid) ? static_cast<unsigned>(ps->dynamic_range) : 0x1u);
    }
    return kr;
}

uint32_t agdc_collect_fbs(uint64_t fbs[RDNA4_AGDC_MAX_FB], uint32_t dispIdx[RDNA4_AGDC_MAX_FB]) {
    uint32_t n = 0u;
    if (gAg.fb) {
        fbs[n]     = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gAg.fb));
        dispIdx[n] = 0u;
        ++n;
    }
    for (uint32_t idx = 1u; idx <= GARNET_DISP_INDEX_MAX && n < RDNA4_AGDC_MAX_FB; ++idx) {
        if (IOService *sec = GarnetDisplayNub::framebufferOf(idx, /*requireOnline=*/false)) {
            fbs[n]     = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sec));
            dispIdx[n] = idx;
            ++n;
            sec->release();
        }
    }
    return n;
}

uint32_t agdc_vendor(void *self, uint32_t cmd, unsigned long *in, unsigned long inLen,
                     unsigned long *outp, unsigned long *outLen, void *args) {
    (void)args;
    gAg.calls++;
    agdc_count_cmd(cmd);

    uint32_t kr = 0xe00002c7u;
    const size_t len = outLen ? static_cast<size_t>(*outLen) : 0u;
    uint8_t *outBytes = reinterpret_cast<uint8_t *>(outp);

    if (cmd == RDNA4_AGDC_CMD_VENDOR_INFO) {
        gAg.vendorInfo++;
        kr = rdna4_agdc_fill_vendor_info(outBytes, len) ? 0xe00002c2u : 0u;
        if (kr) gAg.badLen++;
    } else if (cmd == RDNA4_AGDC_CMD_GPU_CAPABILITY) {
        gAg.gpuCap++;
        uint64_t fbs[RDNA4_AGDC_MAX_FB] {};
        uint32_t dispIdx[RDNA4_AGDC_MAX_FB] {};
        rdna4_agdc_port_state ports[RDNA4_AGDC_MAX_FB] {};
        uint32_t maxPipes = 0u;
        const uint32_t nfb = agdc_collect_fbs(fbs, dispIdx);
        agdc_build_port_states(dispIdx, nfb, ports, &maxPipes);
        const uint32_t uid = static_cast<uint32_t>(kauth_getuid());
        const bool exposeKptrs = rdna4_agdc_caller_sees_kptrs(uid) != 0;
        uint64_t zeroFbs[RDNA4_AGDC_MAX_FB] {};
        const uint64_t pciPtr = exposeKptrs ? reinterpret_cast<uint64_t>(gAg.pci) : 0ull;
        const uint64_t *fbPtrs = exposeKptrs ? fbs : zeroFbs;
        kr = (nfb > 0u && gAg.pci &&
              !rdna4_agdc_fill_gpu_capability_ex(outBytes, len, pciPtr,
                                                 fbPtrs, ports, nfb, maxPipes))
                 ? 0u
                 : 0xe00002c2u;
        if (kr) gAg.badLen++;
    } else if (cmd == RDNA4_AGDC_CMD_LINK_CONFIG) {
        gAg.linkCfg++;
        const uint32_t ep = agdc_read_req_u32(in, inLen, outBytes, len);
        uint64_t fbs[RDNA4_AGDC_MAX_FB] {};
        uint32_t dispIdx[RDNA4_AGDC_MAX_FB] {};
        rdna4_agdc_port_state ports[RDNA4_AGDC_MAX_FB] {};
        const uint32_t nfb = agdc_collect_fbs(fbs, dispIdx);
        agdc_build_port_states(dispIdx, nfb, ports, nullptr);
        if (nfb > 0u && ep >= nfb) {
            kr = 0xe00002f0u;
        } else if (ep > 0u && ep < nfb && dispIdx[ep] > 0u) {
            uint64_t sw = 0ull, sh = 0ull, stride = 0ull, bytes = 0ull, pixHz = 0ull;
            uint32_t snapW = 0u, snapH = 0u, hTot = 0u, vTot = 0u;
            const bool activePlane =
                GarnetDisplayNub::activeRegionForIndex(dispIdx[ep], &sw, &sh, &stride, &bytes);
            const bool onlineSnap =
                GarnetDisplayNub::displayGeometryForIndex(dispIdx[ep], &snapW, &snapH, &pixHz, &hTot, &vTot);
            if (!onlineSnap) {
                uint32_t otg = 0u;
                (void)GarnetDisplayNub::timingForIndex(dispIdx[ep], &otg, &pixHz);
            }
            const rdna4_agdc_sec_geom sg = rdna4_agdc_resolve_secondary_geom(
                activePlane ? 1 : 0, static_cast<uint32_t>(sw), static_cast<uint32_t>(sh),
                onlineSnap ? 1 : 0, snapW, snapH, pixHz, hTot, vTot);
            rdna4_agdc_timing lt {};
            rdna4_agdc_secondary_link_timing(&sg, &lt);
            if (!sg.has_geom) ports[ep].connected = 0u;
            kr = rdna4_agdc_fill_link_config_ex(outBytes, len, ep, &lt, &ports[ep])
                     ? 0xe00002c2u
                     : 0u;
            if (kr) gAg.badLen++;
        } else {
            uint32_t lw = 0u, lh = 0u;
            agdc_endpoint(&lw, &lh);
            kr = agdc_link_config(outBytes, len, 0u, lw, lh, (nfb > 0u) ? &ports[0] : nullptr);
        }
    } else if (cmd == RDNA4_AGDC_CMD_PORT_CAPS) {
        gAg.portCaps++;
        const uint32_t port = agdc_read_req_u32(in, inLen, outBytes, len);
        uint64_t fbs[RDNA4_AGDC_MAX_FB] {};
        uint32_t dispIdx[RDNA4_AGDC_MAX_FB] {};
        rdna4_agdc_port_state ports[RDNA4_AGDC_MAX_FB] {};
        const uint32_t nfb = agdc_collect_fbs(fbs, dispIdx);
        agdc_build_port_states(dispIdx, nfb, ports, nullptr);
        const int prc = rdna4_agdc_fill_port_caps(outBytes, len, port, ports, nfb);
        if (prc == 0) {
            kr = 0u;
        } else if (prc == 2) {
            kr = 0xe00002f0u;
        } else {
            kr = 0xe00002c2u;
            gAg.badLen++;
        }
    } else if (cmd == RDNA4_AGDC_CMD_PIPELINE_CAPS) {
        gAg.pipeCaps++;
        const uint32_t ep = agdc_read_req_u32(in, inLen, outBytes, len);
        uint64_t fbs[RDNA4_AGDC_MAX_FB] {};
        uint32_t dispIdx[RDNA4_AGDC_MAX_FB] {};
        const uint32_t nfb = (ep > 0u) ? agdc_collect_fbs(fbs, dispIdx) : 0u;
        if (ep > 0u && (nfb == 0u || ep >= nfb)) {
            kr = 0xe00002f0u;
        } else {
            uint32_t w = 0u, h = 0u;
            rdna4_agdc_port_state epState {};
            int isPrimary = 1;
            if (ep > 0u) {
                isPrimary = 0;
                uint64_t sw = 0ull, sh = 0ull, stride = 0ull, bytes = 0ull, pixHz = 0ull;
                uint32_t snapW = 0u, snapH = 0u, hTot = 0u, vTot = 0u;
                const bool activePlane =
                    (dispIdx[ep] > 0u) &&
                    GarnetDisplayNub::activeRegionForIndex(dispIdx[ep], &sw, &sh, &stride, &bytes);
                const bool onlineSnap =
                    (dispIdx[ep] > 0u) &&
                    GarnetDisplayNub::displayGeometryForIndex(dispIdx[ep], &snapW, &snapH, &pixHz, &hTot, &vTot);
                const rdna4_agdc_sec_geom sg = rdna4_agdc_resolve_secondary_geom(
                    activePlane ? 1 : 0, static_cast<uint32_t>(sw), static_cast<uint32_t>(sh),
                    onlineSnap ? 1 : 0, snapW, snapH, pixHz, hTot, vTot);
                if (sg.has_geom) {
                    w = sg.w;
                    h = sg.h;
                    (void)rdna4dcn::querySecondaryAgdcPortState(dispIdx[ep], &epState);
                }
            } else {
                epState = agdc_snapshot_primary_state();
                agdc_endpoint(&w, &h);
            }
            const uint32_t pixFmts = rdna4_agdc_plane0_pixel_formats(isPrimary, &epState);
            kr = rdna4_agdc_fill_pipeline_caps_ex(outBytes, len, w, h, pixFmts) ? 0xe00002c2u : 0u;
            if (kr) gAg.badLen++;
        }
    } else {
        // Unhandled selectors (e.g., 0x0003 and 0x2001) fail closed with
        // kIOReturnUnsupported and keep telemetry in Garnet,AgdcSeen.
        gAg.other++;
        agdc_publish_unknown_seen(cmd, in, inLen, len);
    }

    if (gAg.logged < 24u) {
        gAg.logged++;
        char pn[20] = {0};
        proc_selfname(pn, static_cast<int>(sizeof(pn)));
        AGDCLOG("vendor_doDeviceAttribute #%llu on %p cmd %#x len %#lx from pid %d (%s) -> %#x",
                static_cast<unsigned long long>(gAg.calls), self, cmd,
                static_cast<unsigned long>(len), proc_selfpid(), pn, kr);
    }
    return kr;
}

void agdc_d1(void *self) {
    if (gAg.d2) gAg.d2(self);
}

void agdc_d0(void *self) {
    AGDCLOG("deleting AGDC nub %p", self);
    if (gAg.d2) gAg.d2(self);
    if (gAg.opDelete) gAg.opDelete(self, rdna4agdc::kAgdcClassSize);
}

uint32_t agdc_class_checks(const OSMetaClass *mc, rdna4agdc::AgdcResolved *out) {
    auto *scanBuf = static_cast<uint8_t *>(IOMalloc(rdna4agdc::kAgdcScanWindowMax));
    if (!scanBuf) {
        AGDCLOG("REFUSED - AGDC scan window OOM");
        return rdna4agdc::kCodeBytes;
    }
    const rdna4agdc::AgdcResolved r = rdna4agdc::resolve_agdc_runtime(
        KernelAgdcMem{},
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mc)),
        mc->getClassSize(),
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&garnet_ioservice_c2)),
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&garnet_ioservice_d2)),
        scanBuf,
        rdna4agdc::kAgdcScanWindowMax);
    IOFree(scanBuf, rdna4agdc::kAgdcScanWindowMax);
    if (r.status != rdna4agdc::kPublished) {
        AGDCLOG("REFUSED - AGDC dynamic verification status %u (%s)",
                r.status, rdna4agdc::status_name(r.status));
        return r.status;
    }
    if (out) *out = r;
    AGDCLOG("resolved dynamically: vt %#llx opNew %#llx ctor %#llx d2 %#llx opDelete %#llx",
            static_cast<unsigned long long>(r.vtable),
            static_cast<unsigned long long>(r.opNew),
            static_cast<unsigned long long>(r.ctorMeta),
            static_cast<unsigned long long>(r.d2),
            static_cast<unsigned long long>(r.opDelete));
    return rdna4agdc::kPublished;
}

bool agdc_have_wrangler() {
    OSDictionary *m = IOService::serviceMatching("AppleGPUWrangler");
    IOService *w = m ? IOService::copyMatchingService(m) : nullptr;
    if (m) m->release();
    if (!w) {
        AGDCLOG("REFUSED - no AppleGPUWrangler");
        return false;
    }
    w->release();
    return true;
}

void agdc_reset_failed_build(void **copy) {
    gAg.fb     = nullptr;
    gAg.pci    = nullptr;
    gAg.vtCopy = nullptr;
    if (copy) {
        IOFree(copy, (rdna4agdc::kAgdcVtSlots + kVtHdr) * sizeof(void *));
    }
}

uint32_t agdc_build(const OSMetaClass *mc, const rdna4agdc::AgdcResolved &r,
                    IOService *fb, IOService *pci, IOService *provider) {
    void **vt = reinterpret_cast<void **>(static_cast<uintptr_t>(r.vtable));
    void **copy = static_cast<void **>(
        IOMalloc((rdna4agdc::kAgdcVtSlots + kVtHdr) * sizeof(void *)));
    if (!copy) return rdna4agdc::kAlloc;
    memcpy(copy, vt - kVtHdr, (rdna4agdc::kAgdcVtSlots + kVtHdr) * sizeof(void *));
    copy[kVtHdr + 0u]   = reinterpret_cast<void *>(&agdc_d1);
    copy[kVtHdr + 1u]   = reinterpret_cast<void *>(&agdc_d0);
    copy[kVtHdr + 266u] = reinterpret_cast<void *>(&agdc_vendor);
    gAg.d2       = reinterpret_cast<AgdcD2Fn>(static_cast<uintptr_t>(r.d2));
    gAg.opDelete = reinterpret_cast<AgdcOpDeleteFn>(static_cast<uintptr_t>(r.opDelete));
    gAg.fb       = fb;
    gAg.pci      = pci;
    gAg.vtCopy   = copy;

    void *mem = reinterpret_cast<AgdcOpNewFn>(
        static_cast<uintptr_t>(r.opNew))(rdna4agdc::kAgdcClassSize);
    if (!mem) {
        agdc_reset_failed_build(copy);
        return rdna4agdc::kAlloc;
    }
    reinterpret_cast<AgdcCtorFn>(static_cast<uintptr_t>(r.ctorMeta))(mem, mc);
    *reinterpret_cast<void ***>(mem) = copy + kVtHdr;
    mc->instanceConstructed();

    IOService *obj = static_cast<IOService *>(static_cast<OSObject *>(mem));
    if (!obj->init(nullptr)) {
        obj->release();
        agdc_reset_failed_build(copy);
        return rdna4agdc::kStartFailed;
    }
    obj->setName("GarnetAGDC");
    obj->setProperty("Garnet,AGDC", kAgdcToken);

    AgdcVrrSnap vrrSnap {};
    IOLock *lk = agdc_lock_get();
    if (lk) IOLockLock(lk);
    vrrSnap = gAgVrr;
    if (lk) IOLockUnlock(lk);
    if (vrrSnap.valid) {
        agdc_apply_vrr_props(obj, vrrSnap.rangeText, vrrSnap.stateText,
                             vrrSnap.minHz, vrrSnap.maxHz, vrrSnap.active);
    }

    if (!obj->attach(provider)) {
        obj->release();
        agdc_reset_failed_build(copy);
        return rdna4agdc::kStartFailed;
    }

    // Publish gAg.obj under leaf lock, then invoke start() UNLOCKED because
    // AppleGraphicsDeviceControl::start() synchronously dispatches agdc_vendor().
    if (lk) IOLockLock(lk);
    gAg.obj = obj;
    if (lk) IOLockUnlock(lk);

    const bool ok = obj->start(provider);
    gAg.startOk = ok ? 1u : 0u;
    if (!ok) {
        AGDCLOG("start(provider %p) returned false - detaching", provider);
        if (lk) IOLockLock(lk);
        gAg.obj = nullptr;
        if (lk) IOLockUnlock(lk);
        obj->detach(provider);
        obj->release();
        agdc_reset_failed_build(copy);
        return rdna4agdc::kStartFailed;
    }

    gAg.regId = obj->getRegistryEntryID();
    __atomic_store_n(&gAg.published, 1u, __ATOMIC_RELEASE);
    AGDCLOG("PUBLISHED %p regID %#llx under %s; start calls %llu (vi %llu cap %llu link %llu pipe %llu)",
            obj, static_cast<unsigned long long>(gAg.regId), agdc_class_name(provider),
            static_cast<unsigned long long>(gAg.calls),
            static_cast<unsigned long long>(gAg.vendorInfo),
            static_cast<unsigned long long>(gAg.gpuCap),
            static_cast<unsigned long long>(gAg.linkCfg),
            static_cast<unsigned long long>(gAg.pipeCaps));
    return rdna4agdc::kPublished;
}

void agdc_fill_out(uint32_t st, uint64_t *out, unsigned count) {
    const uint32_t pub = __atomic_load_n(&gAg.published, __ATOMIC_ACQUIRE);
    uint64_t v[13] = {
        st,
        static_cast<uint64_t>(pub) | (static_cast<uint64_t>(gAg.startOk) << 1),
        gAg.regId,
        gAg.calls,
        gAg.vendorInfo | (gAg.gpuCap << 32),
        gAg.other | (gAg.badLen << 32),
        0, 0, 0, 0, 0, 0, 0,
    };
    for (unsigned i = 0; i < 7u; ++i) {
        v[6u + i] = (static_cast<uint64_t>(gAg.cmdSeen[i]) << 32) |
                    (gAg.cmdCount[i] & 0xffffffffull);
    }
    if (out) {
        for (unsigned i = 0; i < count && i < 13u; ++i) out[i] = v[i];
    }
}

struct AgdcNativeEnv {
    IOService *fb       = nullptr;
    IOService *pci      = nullptr;
    IOService *provider = nullptr;
    rdna4agdc::AgdcResolved resolved {};

    static const OSMetaClass *meta(const char *name) {
        const OSSymbol *nm = OSSymbol::withCString(name);
        const OSMetaClass *mc = nm ? OSMetaClass::getMetaClassWithName(nm) : nullptr;
        if (nm) nm->release();
        return mc;
    }

    bool latch_on() { return rdna4disp_latched_on(); }
    bool published() { return __atomic_load_n(&gAg.published, __ATOMIC_ACQUIRE) != 0u; }
    uint64_t agdc_meta() {
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(meta("AppleGraphicsDeviceControl")));
    }
    uint64_t pipe_meta() {
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(meta("IOAccelDisplayPipe")));
    }

    uint32_t class_checks(uint64_t am) {
        return agdc_class_checks(
            reinterpret_cast<const OSMetaClass *>(static_cast<uintptr_t>(am)), &resolved);
    }

    bool have_targets() {
        IOService *primary = nullptr;
        if (!rdna4_display_primary(&primary)) {
            if (primary) primary->release();
            AGDCLOG("native: REFUSED - no validated primary framebuffer on target GPU");
            return false;
        }
        fb       = primary;
        pci      = garnet_driver_pci();
        provider = garnet_driver_service_retained();
        const bool ok = fb && pci && provider;
        if (!ok) {
            AGDCLOG("native: REFUSED - fb %p (%s), pci %p, provider %p",
                    fb, fb ? agdc_class_name(fb) : "none", pci, provider);
        }
        return ok;
    }

    bool wrangler() { return agdc_have_wrangler(); }

    uint32_t build(uint64_t am) {
        return agdc_build(
            reinterpret_cast<const OSMetaClass *>(static_cast<uintptr_t>(am)),
            resolved, fb, pci, provider);
    }

    void finish(uint32_t st) {
        if (fb && st != rdna4agdc::kPublished) fb->release();
        if (provider) provider->release();
        fb       = nullptr;
        provider = nullptr;
    }
};

} // namespace

uint32_t rdna4_agdc_native_control(uint64_t arg, uint64_t *out, unsigned count) {
    if (!rdna4agdc::arg_ok(arg)) {
        agdc_fill_out(rdna4agdc::kBadArg, out, count);
        return rdna4agdc::kBadArg;
    }
    if (arg == 0ull) {
        agdc_fill_out(rdna4agdc::kPublished, out, count);
        return rdna4agdc::kPublished;
    }
    if (!agdc_lock_init()) {
        agdc_fill_out(rdna4agdc::kAlloc, out, count);
        return rdna4agdc::kAlloc;
    }
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gAgPublishBusy, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        const uint32_t busySt = __atomic_load_n(&gAg.published, __ATOMIC_ACQUIRE)
                                    ? static_cast<uint32_t>(rdna4agdc::kAlready)
                                    : static_cast<uint32_t>(rdna4agdc::kHeld);
        agdc_fill_out(busySt, out, count);
        return busySt;
    }
    AgdcNativeEnv env;
    const uint32_t st = rdna4agdc::native_flow(env, arg);
    gAg.lastStatus = st;
    env.finish(st);
    __atomic_store_n(&gAgPublishBusy, 0u, __ATOMIC_RELEASE);
    AGDCLOG("native publish -> status %u (%s)", st, rdna4agdc::status_name(st));
    agdc_fill_out(st, out, count);
    return st;
}

namespace rdna4dcn {

void agdcPublishVrrProperties(const char *rangeText, const char *stateText,
                              uint32_t minHz, uint32_t maxHz, bool active) {
    IOLock *lk = agdc_lock_init();
    IOService *target = nullptr;
    if (lk) IOLockLock(lk);
    gAgVrr.valid  = true;
    gAgVrr.active = active;
    gAgVrr.minHz  = minHz;
    gAgVrr.maxHz  = maxHz;
    strlcpy(gAgVrr.rangeText, rangeText ? rangeText : "none", sizeof(gAgVrr.rangeText));
    strlcpy(gAgVrr.stateText, stateText ? stateText : "off", sizeof(gAgVrr.stateText));
    target = gAg.obj;
    if (target && agdc_kptr(target)) target->retain();
    else target = nullptr;
    if (lk) IOLockUnlock(lk);
    if (target) {
        agdc_apply_vrr_props(target, rangeText, stateText, minHz, maxHz, active);
        target->release();
    }
}

void agdcUpdatePrimaryDisplayState(const rdna4_agdc_port_state &state) {
    IOLock *lk = agdc_lock_init();
    if (lk) IOLockLock(lk);
    gAgPrimary = state;
    if (lk) IOLockUnlock(lk);
}

} // namespace rdna4dcn
