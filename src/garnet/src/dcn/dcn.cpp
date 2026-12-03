// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include "dcn_internal.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "dcn41_hdmi_auto_pure.h"
#include "dcn_hdmi_modeset.h"
#include "dcn_multihead.h"
#include "dcn41_regs.h"

#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>

namespace rdna4dcn {

DcnState gDcnInstances[garnet_inst::kMaxGarnetGpus];
DcnState &gDcn = gDcnInstances[0];

ScanState gScan;

rdna4lr_ro gLrInstances[garnet_inst::kMaxGarnetGpus] {};
rdna4lr_ro &gLr = gLrInstances[0];

static inline uint32_t dcn_gpu_slot(const GarnetDriver *owner) {
    if (!owner) return 0u;
    const uint32_t idx = owner->gpuInstanceIndex();
    return idx < garnet_inst::kMaxGarnetGpus ? idx : 0u;
}

uint32_t lr_rreg(void *ctx, uint32_t absDword) {
    return amdgpu::RREG32(*static_cast<amdgpu::DeviceContext *>(ctx), absDword);
}

uint64_t now_ns() {
    uint64_t ticks = mach_absolute_time();
    uint64_t ns = 0ull;
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns;
}

volatile uint32_t gDualDisplayLatch = rdna4hdmiauto::kLatchUnset;

bool dualDisplayLatchedOn() {
    uint32_t state = __atomic_load_n(&gDualDisplayLatch, __ATOMIC_ACQUIRE);
    if (state == rdna4hdmiauto::kLatchUnset) {
        uint32_t argVal = 0u;
        const bool found = PE_parse_boot_argn("garnet-dual-display", &argVal, sizeof(argVal));
        uint32_t expected = rdna4hdmiauto::kLatchUnset;
        __atomic_compare_exchange_n(&gDualDisplayLatch, &expected,
                                    rdna4hdmiauto::dual_display_latch_value(found, argVal),
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        state = __atomic_load_n(&gDualDisplayLatch, __ATOMIC_ACQUIRE);
        if (rdna4hdmiauto::dual_display_latch_is_on(state)) {
            RDNA4LOG("dual-display: boot-arg garnet-dual-display=1 enabled automatic secondary HDMI");
        }
    }
    return rdna4hdmiauto::dual_display_latch_is_on(state);
}

volatile uint32_t gDmLatch = RDNA4DM_LATCH_UNSET;

bool dm_latched_on() {
    uint32_t state = __atomic_load_n(&gDmLatch, __ATOMIC_ACQUIRE);
    if (state == RDNA4DM_LATCH_UNSET) {
        uint32_t v = 0u;
        const bool present = PE_parse_boot_argn("garnet-dmubcmd", &v, sizeof(v));
        uint32_t expected = RDNA4DM_LATCH_UNSET;
        __atomic_compare_exchange_n(&gDmLatch, &expected,
                                    rdna4dm_latch_value(present ? 1 : 0, v),
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        state = __atomic_load_n(&gDmLatch, __ATOMIC_ACQUIRE);
        RDNA4LOG("dmubcmd: boot-arg garnet-dmubcmd %s -> %s",
                 present ? (v == 1u ? "=1" : "!=1") : "absent",
                 rdna4dm_latch_is_on(state) ? "enabled" : "off");
    }
    return rdna4dm_latch_is_on(state) || dualDisplayLatchedOn();
}

uint32_t dcn_rreg(void *ctx, uint32_t regDword) {
    auto *st = static_cast<DcnState *>(ctx);
    dcn41_allow_note_read(&st->allow);
    return amdgpu::RREG32(*st->dev, regDword);
}

bool dcn_display_txn_ok(const char *reason) {
    if (rdna4displaytxn::held()) return true;
    static uint32_t rejectLogCount = 0u;
    if (__atomic_fetch_add(&rejectLogCount, 1u, __ATOMIC_RELAXED) < 8u) {
        RDNA4LOG("dcn: refused %s without active display transaction", reason);
    }
    return false;
}

void dcn_wreg(void *ctx, uint32_t regDword, uint32_t regVal) {
    auto *st = static_cast<DcnState *>(ctx);
    if (!dcn_display_txn_ok("register write")) return;
    if (!dcn41_allow_write(&st->allow, regDword, regVal, st->tag)) {
        const char *detail = nullptr;
        const int code = dcn41_allow_classify(regDword, st->allow.mmio_dwords, nullptr, &detail);
        RDNA4LOG("dcn: blocked write %#010x=%#010x tag=%s reason=%s (%s)",
                 regDword, regVal, st->tag, dcn41_allow_reason_name(code),
                 detail ? detail : "none");
        return;
    }
    amdgpu::WREG32(*st->dev, regDword, regVal);
}

void dcn_udelay(void *ctx, uint32_t microsecs) {
    (void)ctx;
    IODelay(microsecs);
}

int lit_otg() {
    if (!gDcn.armed) return -1;
    for (uint32_t pipe = 0u; pipe < DCN41_NUM_PIPES; ++pipe) {
        bool active = false;
        uint32_t width = 0u;
        uint32_t height = 0u;
        if (dcn41_otg_get_active_size(&gDcn.d, pipe, &active, &width, &height) == DCN41_OK && active) {
            return static_cast<int>(pipe);
        }
    }
    return -1;
}

namespace {

IOService *retain_unique_primary_fb(IOPCIDevice *pci) {
    OSIterator *iter = pci->getChildIterator(gIOServicePlane);
    if (!iter) return nullptr;
    IOService *found = nullptr;
    while (OSObject *obj = iter->getNextObject()) {
        auto *svc = OSDynamicCast(IOService, obj);
        if (svc && svc->metaCast("AMDGarnetPrimaryFramebuffer") && svc->getProvider() == pci) {
            if (found) {
                found->release();
                found = nullptr;
                break;
            }
            found = svc;
            found->retain();
        }
    }
    iter->release();
    return found;
}

IOLock *gDalClockLock = nullptr;
rdna4dal::ClockSnapshot gDalClockCache {};
volatile uint32_t gDalClockValid = 0u;

IOLock *ensure_dal_clock_lock() {
    IOLock *lk = __atomic_load_n(&gDalClockLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        IOLock *created = IOLockAlloc();
        if (created &&
            !OSCompareAndSwapPtr(nullptr, created, reinterpret_cast<void *volatile *>(&gDalClockLock))) {
            IOLockFree(created);
        }
        lk = __atomic_load_n(&gDalClockLock, __ATOMIC_ACQUIRE);
    }
    return lk;
}

bool set_u32_prop(OSDictionary &dict, const char *key, uint32_t val) {
    OSNumber *num = OSNumber::withNumber(val, 32);
    if (!num) return false;
    const bool ok = dict.setObject(key, num);
    num->release();
    return ok;
}

bool append_dal_clock_entry(OSDictionary &root,
                            const rdna4dal::SnapshotClock &meta,
                            const rdna4dal::ClockSnapshotRow &row) {
    OSDictionary *entry = OSDictionary::withCapacity(5);
    OSArray *freqs = OSArray::withCapacity(row.count);
    bool ok = (entry != nullptr) && (freqs != nullptr);
    for (uint32_t idx = 0u; ok && idx < row.count; ++idx) {
        OSNumber *khz = OSNumber::withNumber(row.kHz[idx], 32);
        ok = (khz != nullptr) && freqs->setObject(khz);
        if (khz) khz->release();
    }
    if (ok) {
        ok = entry->setObject("LevelsKHz", freqs) &&
             set_u32_prop(*entry, "RawCount", row.rawCount) &&
             set_u32_prop(*entry, "FineGrained", row.fineGrained);
        if (ok && meta.id != rdna4dal::kClkDppclk) {
            ok = set_u32_prop(*entry, "DcMaxKHz", row.dcMaxKHz) &&
                 set_u32_prop(*entry, "RawDcMax", row.rawDcMax);
        }
        if (ok) ok = root.setObject(meta.name, entry);
    }
    if (freqs) freqs->release();
    if (entry) entry->release();
    return ok;
}

} // namespace

uint32_t dpConnectorSnapshot(uint32_t connector, rdna4_dpcd_snapshot *out, uint64_t deadlineUs) {
    if (!out) return RDNA4_AUX_INVALID;
    *out = {};
    out->version = RDNA4_DPCD_VERSION;
    out->size = sizeof(*out);
    out->connector = connector;
    out->status = RDNA4_AUX_UNAVAILABLE;

    auto *pci = gDcn.owner ? OSDynamicCast(IOPCIDevice, gDcn.owner->getProvider()) : nullptr;
    if (!pci) return out->status;

    const uint64_t pciRegId = pci->getRegistryEntryID();
    rdna4_dpcd_request req { RDNA4_DPCD_VERSION, sizeof(req), connector, 0u, pciRegId, deadlineUs };
    const uint64_t startUs = now_ns() / 1000u;
    const uint32_t reqCheck = rdna4_dpcd_validate(&req, pciRegId, startUs);
    if (reqCheck != RDNA4_AUX_OK) return out->status = reqCheck;

    IOService *fbSvc = retain_unique_primary_fb(pci);
    if (!fbSvc) return out->status;

    if (const OSSymbol *fnSym = OSSymbol::withCString(RDNA4_DPCD_FUNCTION)) {
        const IOReturn rc = fbSvc->callPlatformFunction(fnSym, false, &req, out, nullptr, nullptr);
        fnSym->release();
        if (rc != kIOReturnSuccess) out->status = RDNA4_AUX_UNAVAILABLE;
    } else {
        out->status = RDNA4_AUX_UNAVAILABLE;
    }
    fbSvc->release();

    const bool badHeader = (out->version != RDNA4_DPCD_VERSION || out->size != sizeof(*out) ||
                            out->pciRegistryId != pciRegId || out->connector != connector ||
                            out->status > RDNA4_AUX_UNAVAILABLE || out->sampledUs >= deadlineUs);
    const bool badPayload = (out->status == RDNA4_AUX_OK &&
                             (!out->generation || out->aux >= 4u || out->hpd >= 4u ||
                              out->sampledUs < startUs || (now_ns() / 1000u) >= deadlineUs));
    if (badHeader || badPayload) {
        out->status = RDNA4_AUX_INVALID;
    }
    return out->status;
}

uint32_t dpBoundSnapshot(uint32_t dp, uint32_t dig, uint32_t otg,
                         rdna4_bound_snapshot *out, uint64_t deadlineUs) {
    if (!out) return RDNA4_AUX_INVALID;
    *out = {};
    out->version = 1u;
    out->size = sizeof(*out);
    out->binding = RDNA4_BIND_INVALID;
    out->link.status = RDNA4_AUX_UNAVAILABLE;

    auto *pci = gDcn.owner ? OSDynamicCast(IOPCIDevice, gDcn.owner->getProvider()) : nullptr;
    if (!pci) return out->link.status;

    const uint64_t startUs = now_ns() / 1000u;
    rdna4_bound_request req { 1u, sizeof(req), dp, dig, otg, 0u, pci->getRegistryEntryID(), deadlineUs };
    const uint32_t reqCheck = rdna4_bound_validate(&req, req.pciRegistryId, startUs);
    if (reqCheck != RDNA4_AUX_OK) return out->link.status = reqCheck;

    IOService *fbSvc = retain_unique_primary_fb(pci);
    if (!fbSvc) return out->link.status;

    if (const OSSymbol *fnSym = OSSymbol::withCString(RDNA4_DPCD_BOUND_FUNCTION)) {
        const IOReturn rc = fbSvc->callPlatformFunction(fnSym, false, &req, out, nullptr, nullptr);
        fnSym->release();
        if (rc != kIOReturnSuccess) out->link.status = RDNA4_AUX_UNAVAILABLE;
    }
    fbSvc->release();

    const auto &lnk = out->link;
    if (lnk.status == RDNA4_AUX_OK) {
        const bool routeMismatch =
            (out->version != 1u || out->size != sizeof(*out) || out->binding != RDNA4_BIND_OK ||
             out->dp != dp || out->dig != dig || out->otg != otg ||
             lnk.version != RDNA4_DPCD_VERSION || lnk.size != sizeof(lnk) ||
             lnk.pciRegistryId != req.pciRegistryId || !lnk.generation ||
             lnk.connector >= RDNA4_DPCD_PORTS || lnk.directDp != 1u ||
             (lnk.connectorObj & 0xfffff0ffu) != 0x3013u ||
             lnk.aux >= 4u || lnk.hpd >= 4u || rdna4_binding_encoder(lnk.encoderObj) != dig ||
             ((out->beControl >> 28) & 7u) != lnk.hpd || (out->beControl & 7u) != 0u ||
             ((out->beControl >> 8) & 0x7fu) != (1u << dp) ||
             (out->feControl & 7u) != otg || (out->feControl & 0x100000u) != 0u ||
             lnk.sampledUs < startUs || lnk.sampledUs >= deadlineUs ||
             (now_ns() / 1000u) >= deadlineUs ||
             (out->phyMux & 3u) != 0u || (out->portType & 1u) != 0u);
        if (routeMismatch) out->link.status = RDNA4_AUX_INVALID;
    }
    return out->link.status;
}

static rdna4dp::SinkLink dpObserveBound(void *, const rdna4dp::AuxRoute &route) {
    rdna4_bound_snapshot snap {};
    const uint32_t xport = dpBoundSnapshot(route.dp, route.dig, route.otg, &snap, now_ns() / 1000u + 50000u);
    const auto &raw = snap.link;
    rdna4dp::SinkLink decoded {};

    if (xport == RDNA4_AUX_OK) {
        decoded = rdna4dp::decodeDpcd(raw.config, sizeof(raw.config), raw.lanes, sizeof(raw.lanes));
    } else if (snap.binding == RDNA4_BIND_CHANGED) {
        decoded.status = rdna4dp::SinkStatus::changed;
    } else if (xport == RDNA4_AUX_BUSY) {
        decoded.status = rdna4dp::SinkStatus::busy;
    } else if (snap.binding != RDNA4_BIND_OK && snap.binding != RDNA4_BIND_TRANSPORT &&
               snap.binding != RDNA4_BIND_INVALID) {
        decoded.status = rdna4dp::SinkStatus::invalidRoute;
    } else {
        switch (xport) {
            case RDNA4_AUX_BUSY: decoded.status = rdna4dp::SinkStatus::busy; break;
            case RDNA4_AUX_DISCONNECTED: decoded.status = rdna4dp::SinkStatus::disconnected; break;
            case RDNA4_AUX_TIMEOUT: decoded.status = rdna4dp::SinkStatus::timeout; break;
            case RDNA4_AUX_SHORT: decoded.status = rdna4dp::SinkStatus::shortRead; break;
            case RDNA4_AUX_DEFER: decoded.status = rdna4dp::SinkStatus::deferred; break;
            case RDNA4_AUX_CHANGED: decoded.status = rdna4dp::SinkStatus::changed; break;
            case RDNA4_AUX_NACK: decoded.status = rdna4dp::SinkStatus::nack; break;
            default: decoded.status = rdna4dp::SinkStatus::unavailable; break;
        }
    }

    if (xport == RDNA4_AUX_OK && decoded.status == rdna4dp::SinkStatus::observed) {
        decoded.connector = raw.connector;
        decoded.aux = raw.aux;
        decoded.hpd = raw.hpd;
        decoded.encoderObj = raw.encoderObj;
    }

    RDNA4LOG("dcn-dpcd-bound: dp=%u be=%u otg=%u conn=%u enc=%#x aux=%u hpd=%u beCtl=%#x feSrc=%#x "
             "phyMux=%#x portType=%#x bind=%u xport=%u sink=%s kbps=%u lanes=%u code=%u cr=%u eq=%u",
             route.dp, route.dig, route.otg, raw.connector, raw.encoderObj, raw.aux, raw.hpd,
             snap.beControl, snap.feControl, snap.phyMux, snap.portType, snap.binding, xport,
             rdna4dp::sinkStatusName(decoded.status), decoded.configuredRateKbps,
             decoded.configuredLanes, decoded.configuredCoding, decoded.clockRecovery, decoded.channelEq);
    return decoded;
}

static const rdna4dp::AuxReader kDpBoundReader {
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, dpObserveBound
};

static bool dpGatherUnbound() {
    bool anyObserved = false;
    const uint64_t deadline = now_ns() / 1000u + 50000u;
    for (uint32_t port = 0u; port < RDNA4_DPCD_PORTS; ++port) {
        rdna4_dpcd_snapshot raw {};
        const uint32_t xport = dpConnectorSnapshot(port, &raw, deadline);
        const rdna4dp::SinkLink decoded = (xport == RDNA4_AUX_OK)
            ? rdna4dp::decodeDpcd(raw.config, sizeof(raw.config), raw.lanes, sizeof(raw.lanes))
            : rdna4dp::SinkLink {};
        RDNA4LOG("dcn-dpcd: conn=%u pci=%llu gen=%llu aux=%u hpd=%u obj=%#x/%#x xport=%u sink=%s "
                 "kbps=%u lanes=%u code=%u cr=%u eq=%u",
                 port, static_cast<unsigned long long>(raw.pciRegistryId),
                 static_cast<unsigned long long>(raw.generation), raw.aux, raw.hpd,
                 raw.connectorObj, raw.encoderObj, xport, rdna4dp::sinkStatusName(decoded.status),
                 decoded.configuredRateKbps, decoded.configuredLanes, decoded.configuredCoding,
                 decoded.clockRecovery, decoded.channelEq);
        anyObserved = anyObserved || (xport == RDNA4_AUX_OK);
        if (xport == RDNA4_AUX_UNAVAILABLE && !raw.pciRegistryId) break;
        if ((now_ns() / 1000u) >= deadline) break;
    }
    return anyObserved;
}

uint32_t dpSnapshot(uint32_t consoleOtg, rdna4dp::Snapshot *out, const rdna4dp::AuxReader *reader) {
    if (!out) return 0u;
    *out = rdna4dp::snapshotWithSink(&gLr, consoleOtg, reader ? reader : &kDpBoundReader);
    if (!reader && out->sink.status != rdna4dp::SinkStatus::observed) {
        (void)dpGatherUnbound();
    }
    return out->status == rdna4dp::Status::ready ? 1u : 0u;
}

uint32_t dpPreflight(uint32_t consoleOtg, const rdna4dp::Timing *target,
                     rdna4dp::Snapshot *source, rdna4dp::Bandwidth *bandwidth,
                     const rdna4dp::AuxReader *reader) {
    if (!source || !bandwidth) return 0u;
    const uint32_t ready = dpSnapshot(consoleOtg, source, reader);
    *bandwidth = rdna4dp::bandwidth(*source, target ? *target : rdna4dp::Timing {});
    return ready;
}

static void dp_log_preflight(uint32_t otg, const rdna4dp::Timing &target, const char *why) {
    rdna4dp::Snapshot snap {};
    rdna4dp::Bandwidth bw {};
    (void)dpPreflight(otg, &target, &snap, &bw);
    RDNA4LOG("dcn-dp %s: st=%s mask=%#x dp=%u otg=%u be=%u phy=%u hpd=%u lanes=%u trained=%u sst=%u "
             "bpc=%u fmt=%u dsc=%u fec=%u/%u kbps=%u code=%u",
             why, rdna4dp::statusName(snap.status), snap.activeMask, snap.dp, snap.otg, snap.dig,
             snap.phy, snap.hpd, snap.lanes, snap.trained, snap.sst, snap.bpc,
             static_cast<uint32_t>(snap.format), snap.dsc, snap.fecEnabled, snap.fecActive,
             snap.rateKbps, snap.coding);
    RDNA4LOG("dcn-dp %s: sink=%s kbps=%u lanes=%u code=%u noTrain=%u cr=%u eq=%u boundRate=%u "
             "conn=%u aux=%u hpd=%u enc=%#x",
             why, rdna4dp::sinkStatusName(snap.sink.status), snap.sink.configuredRateKbps,
             snap.sink.configuredLanes, snap.sink.configuredCoding, snap.sink.trainingDisabled,
             snap.sink.clockRecovery, snap.sink.channelEq, snap.rateFromSinkStatus,
             snap.sink.connector, snap.sink.aux, snap.sink.hpd, snap.sink.encoderObj);
    RDNA4LOG("dcn-dp %s: mode=%ux%u tot=%ux%u pclk=%llu reqBps=%llu capBps=%llu verdict=%s",
             why, target.width, target.height, target.hTotal, target.vTotal,
             static_cast<unsigned long long>(target.pixelHz),
             static_cast<unsigned long long>(bw.requiredBps),
             static_cast<unsigned long long>(bw.payloadBps),
             rdna4dp::decisionName(bw.decision));
}

void dcn_log_dp_preflight(uint32_t otg, const rdna4dp::Timing &target, const char *why) {
    dp_log_preflight(otg, target, why);
}

uint32_t liveRaster(uint32_t *hAct, uint32_t *vAct, uint32_t *hTot, uint32_t *vTot,
                    uint32_t *hFront, uint32_t *hSync, uint32_t *vFront, uint32_t *vSync,
                    uint64_t *pixelClockHz) {
    return rdna4lr_live(&gLr, hAct, vAct, hTot, vTot, hFront, hSync, vFront, vSync, pixelClockHz);
}

uint32_t roScanSurface(rdna4_sf_dcn *s) {
    return rdna4lr_scan_surface(&gLr, s);
}

void dcn_dal_clear_clock_snapshot() {
    __atomic_store_n(&gDalClockValid, 0u, __ATOMIC_RELEASE);
    IOLock *lk = __atomic_load_n(&gDalClockLock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOLockLock(lk);
    gDalClockCache = {};
    __atomic_store_n(&gDalClockValid, 0u, __ATOMIC_RELEASE);
    IOLockUnlock(lk);
}

bool dcn_dal_clock_snapshot(rdna4dal::ClockSnapshot *out) {
    if (__atomic_load_n(&gDalClockValid, __ATOMIC_ACQUIRE) == 0u) return false;
    IOLock *lk = __atomic_load_n(&gDalClockLock, __ATOMIC_ACQUIRE);
    if (!lk) return false;
    IOLockLock(lk);
    const bool ready = __atomic_load_n(&gDalClockValid, __ATOMIC_ACQUIRE) != 0u;
    if (ready && out) *out = gDalClockCache;
    IOLockUnlock(lk);
    return ready;
}

bool dcn_dal_refresh_clock_snapshot(GarnetDriver *owner, rdna4dal::ClockSnapshot *out) {
    if (dcn_dal_clock_snapshot(out)) return true;
    if (!owner || gLr.state != RDNA4LR_READY || rdna4displaytxn::held_for(0u)) return false;
    publishDalClockSnapshot(owner);
    return dcn_dal_clock_snapshot(out);
}

void publishDalClockSnapshot(GarnetDriver *owner) {
    const auto *dev = owner->deviceContext();
    if (!dev || !dev->smuOnline) {
        RDNA4LOG("dmcub-fw: DAL clock snapshot skipped (SMU offline)");
        return;
    }
    const uint32_t timerWord = dcn41_abs_rd(&gLr.d, rdna4dal::kDchubTimerOffset, 2u);
    if (timerWord == DCN41_BAD_OFFSET) return;

    auto *snap = static_cast<rdna4dal::ClockSnapshot *>(IOMalloc(sizeof(rdna4dal::ClockSnapshot)));
    if (!snap) return;

    if (amdgpu::smu_dal_query_clock_snapshot(*dev, timerWord, *snap) == kIOReturnSuccess) {
        if (IOLock *lk = ensure_dal_clock_lock()) {
            IOLockLock(lk);
            gDalClockCache = *snap;
            __atomic_store_n(&gDalClockValid, 1u, __ATOMIC_RELEASE);
            IOLockUnlock(lk);
        }
        OSDictionary *props = OSDictionary::withCapacity(11);
        bool ok = (props != nullptr) &&
                  set_u32_prop(*props, "UmcChannels", snap->umcChannels) &&
                  set_u32_prop(*props, "Clk0PllReq", snap->references.pllRequest) &&
                  set_u32_prop(*props, "Clk0DpRefDfs", snap->references.dpRefDfs) &&
                  set_u32_prop(*props, "DchubGlobalTimerCntl", snap->references.dchubTimer);
        for (const auto &clk : rdna4dal::kSnapshotClocks) {
            if (!ok) break;
            ok = append_dal_clock_entry(*props, clk, snap->*clk.row);
        }
        if (ok && owner->setProperty("garnet-dal-clock-snapshot", props)) {
            RDNA4LOG("dmcub-fw: published DAL clock snapshot (%u UMC channels)", snap->umcChannels);
        }
        if (props) props->release();
    }
    IOFree(snap, sizeof(rdna4dal::ClockSnapshot));
}

void attach(GarnetDriver *owner) {
    (void)dm_latched_on();                                   // 0.0.625: latch garnet-dmubcmd at start
    (void)dualDisplayLatchedOn();
    (void)odmCombineLatchedOn();
    (void)dpMstLatchedOn();
    (void)hdmiFrlLatchedOn();
    if (!owner) return;
    const uint32_t gpuIdx = dcn_gpu_slot(owner);
    rdna4lr_ro &lr = gLrInstances[gpuIdx];
    if (lr.state != RDNA4LR_NONE) return;
    amdgpu::DeviceContext *dev = owner->deviceContext();
    if (!dev || !dev->rmmio || dev->rmmioSize == 0) {
        RDNA4LOG("dcn: read-only raster unavailable on gpu=%u (BAR5 unmapped)", gpuIdx);
        return;
    }
    const IpDiscovery &disc = owner->ipDisc();
    IpDiscovery::IpEntry dmu {};
    if (!disc.isValid() || !disc.findIp(IpDiscovery::HwDmu, 0, dmu) || dmu.numBases < DCN41_NUM_SEGS) {
        RDNA4LOG("dcn: read-only raster unavailable on gpu=%u (missing DMU %u segments)", gpuIdx, DCN41_NUM_SEGS);
        return;
    }
    uint32_t seg[DCN41_NUM_SEGS];
    for (uint32_t idx = 0u; idx < DCN41_NUM_SEGS; ++idx) {
        seg[idx] = dmu.bases[idx];
    }
    const uint32_t built = rdna4lr_ro_build(&lr, dev, lr_rreg, seg, static_cast<uint32_t>(dev->rmmioSize / 4));
    RDNA4LOG("dcn: gpu=%u read-only raster %s (rc=%d segs=%08x %08x %08x %08x %08x)",
             gpuIdx, built ? "ready" : "failed", lr.init_rc,
             seg[0], seg[1], seg[2], seg[3], seg[4]);
}

static IOLock *gDcnBindLock { nullptr };
static volatile uint32_t gDcnIrqActive[garnet_inst::kMaxGarnetGpus] {};

static IOLock *ensure_dcn_bind_lock() {
    IOLock *lk = __atomic_load_n(&gDcnBindLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        IOLock *fresh = IOLockAlloc();
        if (fresh && !OSCompareAndSwapPtr(nullptr, fresh, reinterpret_cast<void *volatile *>(&gDcnBindLock))) {
            IOLockFree(fresh);
        }
        lk = __atomic_load_n(&gDcnBindLock, __ATOMIC_ACQUIRE);
    }
    return lk;
}

void detach(GarnetDriver *owner) {
    if (!owner) return;
    const uint32_t gpuIdx = dcn_gpu_slot(owner);
    IOLock *lk = ensure_dcn_bind_lock();
    if (lk) IOLockLock(lk);
    DcnState &st = gDcnInstances[gpuIdx];
    if (st.owner == owner) {
        __atomic_store_n(&st.armed, false, __ATOMIC_SEQ_CST);
        for (uint32_t waitMs = 0u; waitMs < 500u; ++waitMs) {
            if (__atomic_load_n(&gDcnIrqActive[gpuIdx], __ATOMIC_SEQ_CST) == 0u) break;
            IOSleep(1);
        }
        if (__atomic_load_n(&gDcnIrqActive[gpuIdx], __ATOMIC_SEQ_CST) == 0u) {
            st = DcnState{};
        }
    }
    gLrInstances[gpuIdx] = rdna4lr_ro{};
    (void)garnet_registry_attach_dcn(gpuIdx, nullptr);
    if (lk) IOLockUnlock(lk);
}

static uint32_t arm_display_locked(GarnetDriver *owner);

uint32_t bind(GarnetDriver *owner) {
    const uint32_t gpuIdx = dcn_gpu_slot(owner);
    if (__atomic_load_n(&gDcnInstances[gpuIdx].armed, __ATOMIC_ACQUIRE)) return 0u;
    IOLock *bindLock = ensure_dcn_bind_lock();
    if (!bindLock) return 1u;
    IOLockLock(bindLock);
    const uint32_t rc = arm_display_locked(owner);
    IOLockUnlock(bindLock);
    return rc;
}

static uint32_t arm_display_locked(GarnetDriver *owner) {
    if (!owner) return 1u;
    const uint32_t gpuIdx = dcn_gpu_slot(owner);
    DcnState &st = gDcnInstances[gpuIdx];
    if (st.armed) return 0u;

    st.owner = owner;
    st.dev = owner->deviceContext();
    if (!st.dev || !st.dev->rmmio || st.dev->rmmioSize == 0) {
        RDNA4LOG("dcn: gpu=%u BAR5 unavailable; display control inactive", gpuIdx);
        return 2u;
    }

    const IpDiscovery &disc = owner->ipDisc();
    if (!disc.isValid()) {
        RDNA4LOG("dcn: gpu=%u IP discovery invalid; display control inactive", gpuIdx);
        return 3u;
    }
    IpDiscovery::IpEntry dmu {};
    if (!disc.findIp(IpDiscovery::HwDmu, 0, dmu) || dmu.numBases < DCN41_NUM_SEGS) {
        RDNA4LOG("dcn: gpu=%u DMU entry missing %u segments; display control inactive", gpuIdx, DCN41_NUM_SEGS);
        return 4u;
    }
    for (uint32_t idx = 0u; idx < DCN41_NUM_SEGS; ++idx) {
        st.seg[idx] = dmu.bases[idx];
    }

    const uint32_t mmioDwords = static_cast<uint32_t>(st.dev->rmmioSize / 4);
    const int allowRc = dcn41_allow_init(&st.allow, st.seg, mmioDwords);
    if (allowRc != DCN41_ALLOW_OK) {
        RDNA4LOG("dcn: gpu=%u allowlist init rejected (%s) segs=%08x %08x %08x %08x %08x dwords=%u",
                 gpuIdx, dcn41_allow_reason_name(allowRc), st.seg[0], st.seg[1], st.seg[2],
                 st.seg[3], st.seg[4], mmioDwords);
        st.initStatus = 5u;
        return 5u;
    }

    const int devRc = dcn41_dev_init(&st.d, &st, dcn_rreg, dcn_wreg, dcn_udelay,
                                     st.seg, mmioDwords, 0u);
    if (devRc != DCN41_OK) {
        RDNA4LOG("dcn: gpu=%u dcn41_dev_init failed (%d)", gpuIdx, devRc);
        st.initStatus = 6u;
        return 6u;
    }

    // Constrain scanout flip targets to the hardware-configured FB MC aperture.
    const uint32_t fbBaseReg = amdgpu::RREG32(*st.dev, st.seg[2] + 0x475u);
    const uint32_t fbTopReg = amdgpu::RREG32(*st.dev, st.seg[2] + 0x476u);
    if (fbTopReg > fbBaseReg) {
        (void)dcn41_dev_set_scanout_window(&st.d,
                                           static_cast<uint64_t>(fbBaseReg) << 24,
                                           (static_cast<uint64_t>(fbTopReg) + 1u) << 24);
    }

    __atomic_store_n(&st.armed, true, __ATOMIC_RELEASE);
    st.initStatus = 0u;
    (void)garnet_registry_attach_dcn(gpuIdx, &st);
    RDNA4LOG("dcn: gpu=%u display layer armed segs=%08x %08x %08x %08x %08x bar5=%u dw allow=%u/%u",
             gpuIdx, st.seg[0], st.seg[1], st.seg[2], st.seg[3], st.seg[4], mmioDwords,
             dcn41_allow_range_count(), dcn41_allow_total_dwords());

    if (gpuIdx == 0u && !st.goldenValid && amdgpu::native_s1b_state().gate == rdna4native::kGateOn) {
        const int activeOtg = lit_otg();
        if (activeOtg >= 0 &&
            dcn41_otg_read_timing(&st.d, static_cast<uint32_t>(activeOtg), &st.golden) == DCN41_OK) {
            st.goldenValid = true;
            RDNA4LOG("dcn: captured boot timing snapshot on OTG %d", activeOtg);
        }
    }
    return 0u;
}

uint32_t otg_reg(uint32_t baseOff, uint32_t pipeIdx) {
    return gDcn.seg[2] + baseOff + 0x80u * pipeIdx;
}

uint32_t hubp_reg(uint32_t baseOff, uint32_t planeIdx) {
    return gDcn.seg[2] + baseOff + 0xdcu * planeIdx;
}

void crc_enable(uint32_t otg, uint32_t w, uint32_t h) {
    gDcn.tag = "crcset";
    dcn_wreg(&gDcn, otg_reg(kOffCrcWinAX, otg), (w & 0x7FFFu) << 16);
    dcn_wreg(&gDcn, otg_reg(kOffCrcWinAY, otg), (h & 0x7FFFu) << 16);
    dcn_wreg(&gDcn, otg_reg(kOffCrcWinBX, otg), (w & 0x7FFFu) << 16);
    dcn_wreg(&gDcn, otg_reg(kOffCrcWinBY, otg), (h & 0x7FFFu) << 16);
    uint32_t ctrl = dcn_rreg(&gDcn, otg_reg(kOffCrcCntl, otg));
    ctrl &= ~(0x00000001u | 0x00000010u | 0x00700000u);
    ctrl |= 0x00000011u;
    dcn_wreg(&gDcn, otg_reg(kOffCrcCntl, otg), ctrl);
}

void crc_disable(uint32_t otg) {
    gDcn.tag = "crcoff";
    uint32_t ctrl = dcn_rreg(&gDcn, otg_reg(kOffCrcCntl, otg));
    ctrl &= ~(0x00000001u | 0x00000010u);
    dcn_wreg(&gDcn, otg_reg(kOffCrcCntl, otg), ctrl);
}

void crc_read(uint32_t otg, uint32_t *rg, uint32_t *b) {
    if (rg) *rg = dcn_rreg(&gDcn, otg_reg(kOffCrcDataRG, otg));
    if (b) *b = dcn_rreg(&gDcn, otg_reg(kOffCrcDataB, otg));
}

void wait_frames(uint32_t otg, uint32_t count) {
    uint32_t baseCount = 0u;
    if (dcn41_otg_get_frame_count(&gDcn.d, otg, &baseCount) != DCN41_OK) {
        IOSleep(20u * count);
        return;
    }
    for (uint32_t step = 0u; step < 40u * count; ++step) {
        IOSleep(1u);
        uint32_t curCount = 0u;
        if (dcn41_otg_get_frame_count(&gDcn.d, otg, &curCount) != DCN41_OK) return;
        if (dcn41_frame_delta(baseCount, curCount) >= count) return;
    }
}

uint64_t measure_refresh_mhz(uint32_t otg, uint32_t windowMs, uint32_t *framesOut) {
    uint32_t startFrame = 0u;
    uint32_t endFrame = 0u;
    if (framesOut) *framesOut = 0u;
    if (dcn41_otg_get_frame_count(&gDcn.d, otg, &startFrame) != DCN41_OK) return 0ull;
    const uint64_t tStart = now_ns();
    IOSleep(windowMs);
    if (dcn41_otg_get_frame_count(&gDcn.d, otg, &endFrame) != DCN41_OK) return 0ull;
    const uint64_t tEnd = now_ns();
    if (framesOut) *framesOut = dcn41_frame_delta(startFrame, endFrame);
    if (tEnd <= tStart) return 0ull;
    return dcn41_refresh_mhz(startFrame, endFrame, tEnd - tStart);
}

int flip_program(uint64_t mcAddr, const char *tag) {
    const int linearRc = dcn41_hubp_require_linear(&gDcn.d, gDcn.flipHubp);
    if (linearRc != DCN41_OK) return linearRc;
    gDcn.tag = tag;
    return dcn41_hubp_program_flip(&gDcn.d, gDcn.flipHubp, mcAddr, 0u, false, false);
}

void flip_restore(const char *reason) {
    if (!gDcn.flipPrepared || gDcn.origMc == 0ull) return;
    const int rc = flip_program(gDcn.origMc, "flipback");
    if (rc == DCN41_OK) {
        gDcn.flipHeld = false;
        gDcn.heldFrames = 0u;
        ++gDcn.flipsOut;
    }
    RDNA4LOG("dcn-flip: restore (%s) mc=%#llx rc=%d",
             reason, static_cast<unsigned long long>(gDcn.origMc), rc);
}

void flip_restore_if_held(const char *reason) {
    if (gDcn.flipHeld) {
        ++gDcn.watchdogRestores;
        flip_restore(reason);
    }
}

uint32_t flip_prepare() {
    if (gDcn.flipPrepared) return 0u;
    if (!gDcn.armed) return 1u;

    const int activeOtg = lit_otg();
    if (activeOtg < 0) {
        RDNA4LOG("dcn-flip: no active OTG");
        return 2u;
    }
    gDcn.flipOtg = static_cast<uint32_t>(activeOtg);
    gDcn.flipHubp = static_cast<uint32_t>(activeOtg);
    if (dcn41_hubp_require_linear(&gDcn.d, gDcn.flipHubp) != DCN41_OK) return 5u;

    uint64_t primaryMc = 0ull;
    if (dcn41_hubp_read_primary_addr(&gDcn.d, gDcn.flipHubp, &primaryMc) != DCN41_OK || primaryMc == 0ull) {
        RDNA4LOG("dcn-flip: invalid HUBP%u primary addr %#llx",
                 gDcn.flipHubp, static_cast<unsigned long long>(primaryMc));
        return 3u;
    }
    gDcn.origMc = primaryMc;

    const uint32_t dimReg = dcn_rreg(&gDcn, hubp_reg(kOffViewportDim, gDcn.flipHubp));
    const uint32_t pitchReg = dcn_rreg(&gDcn, hubp_reg(kOffSurfPitch, gDcn.flipHubp));
    const uint32_t cfgReg = dcn_rreg(&gDcn, hubp_reg(kOffSurfConfig, gDcn.flipHubp));
    const uint32_t tileReg = dcn_rreg(&gDcn, hubp_reg(kOffTilingConfig, gDcn.flipHubp));
    gDcn.fbWidth = dimReg & 0xFFFFu;
    gDcn.fbHeight = (dimReg >> 16) & 0xFFFFu;
    gDcn.fbPitchPx = (pitchReg & 0xFFFFu) + 1u;
    gDcn.fbPixFmt = cfgReg & 0x7Fu;
    gDcn.fbSwMode = tileReg & 0x1Fu;

    if (gDcn.fbWidth == 0u || gDcn.fbHeight == 0u || gDcn.fbPitchPx < gDcn.fbWidth ||
        gDcn.fbWidth > 8192u || gDcn.fbHeight > 8192u || gDcn.fbPitchPx > 16384u) {
        RDNA4LOG("dcn-flip: unsupported geometry %ux%u pitch=%u",
                 gDcn.fbWidth, gDcn.fbHeight, gDcn.fbPitchPx);
        return 4u;
    }
    if (gDcn.fbPixFmt != 8u && gDcn.fbPixFmt != 10u) {
        RDNA4LOG("dcn-flip: unsupported pixel format %u", gDcn.fbPixFmt);
        return 5u;
    }

    amdgpu::BringupContext *bc = gDcn.owner ? gDcn.owner->bringupContext() : nullptr;
    if (!bc || !bc->gmc.vram_alloc.is_inited()) {
        RDNA4LOG("dcn-flip: VRAM allocator uninitialized");
        return 6u;
    }

    const uint64_t planeBytes = static_cast<uint64_t>(gDcn.fbPitchPx) * gDcn.fbHeight * 4ull;
    amdgpu::VRAMAllocation testAlloc {};
    if (!bc->gmc.vram_alloc.alloc(planeBytes, 65536u, &testAlloc)) {
        RDNA4LOG("dcn-flip: VRAM alloc failed (%llu B)", static_cast<unsigned long long>(planeBytes));
        return 7u;
    }
    gDcn.testMc = testAlloc.gpu_va;
    gDcn.testBytes = planeBytes;

    if (bc->gmc.vram_start != gDcn.dev->vramMcBase || testAlloc.gpu_va < bc->gmc.vram_start) {
        RDNA4LOG("dcn-flip: vram base mismatch start=%#llx mcBase=%#llx va=%#llx",
                 static_cast<unsigned long long>(bc->gmc.vram_start),
                 static_cast<unsigned long long>(gDcn.dev->vramMcBase),
                 static_cast<unsigned long long>(testAlloc.gpu_va));
        bc->gmc.vram_alloc.free(testAlloc);
        return 10u;
    }
    gDcn.testVramOff = testAlloc.gpu_va - bc->gmc.vram_start;

    if (!amdgpu::bar0_range_ok(*gDcn.dev, gDcn.testVramOff, planeBytes)) {
        RDNA4LOG("dcn-flip: buffer vram+%#llx (%llu B) exceeds BAR0 (%zu B)",
                 static_cast<unsigned long long>(gDcn.testVramOff),
                 static_cast<unsigned long long>(planeBytes), gDcn.dev->bar0Size);
        return 8u;
    }
    if (gDcn.testMc == gDcn.origMc) {
        RDNA4LOG("dcn-flip: allocated plane aliases console MC");
        return 9u;
    }

    static constexpr uint32_t kColorBands[4] = {
        0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu
    };
    volatile uint32_t *basePx = reinterpret_cast<volatile uint32_t *>(gDcn.dev->bar0 + gDcn.testVramOff);
    for (uint32_t row = 0u; row < gDcn.fbHeight; ++row) {
        const uint32_t bandIdx = (row * 4u) / gDcn.fbHeight;
        const uint32_t fillColor = kColorBands[bandIdx > 3u ? 3u : bandIdx];
        volatile uint32_t *dstRow = basePx + static_cast<uint64_t>(row) * gDcn.fbPitchPx;
        for (uint32_t col = 0u; col < gDcn.fbPitchPx; ++col) {
            dstRow[col] = fillColor;
        }
    }
    amdgpu::storeFence();

    gDcn.flipPrepared = true;
    RDNA4LOG("dcn-flip: prepared HUBP%u %ux%u pitch=%u fmt=%u sw=%u console=%#llx test=%#llx(vram+%#llx,%lluB) otg=%u",
             gDcn.flipHubp, gDcn.fbWidth, gDcn.fbHeight, gDcn.fbPitchPx, gDcn.fbPixFmt, gDcn.fbSwMode,
             static_cast<unsigned long long>(gDcn.origMc), static_cast<unsigned long long>(gDcn.testMc),
             static_cast<unsigned long long>(gDcn.testVramOff), static_cast<unsigned long long>(planeBytes),
             gDcn.flipOtg);
    return 0u;
}

void scanEscape(const char *reason);
void scanLogState();

bool ihEntryForGpu(uint32_t gpuIdx, uint32_t clientId, uint32_t srcId, uint32_t srcData0) {
    if (gpuIdx == 0u) {
        return ihEntry(clientId, srcId, srcData0);
    }
    if (clientId != DCN41_IH_CLIENT_DCE) return false;
    if (gpuIdx >= garnet_inst::kMaxGarnetGpus) return true;

    __atomic_fetch_add(&gDcnIrqActive[gpuIdx], 1u, __ATOMIC_SEQ_CST);
    DcnState &st = gDcnInstances[gpuIdx];
    if (!__atomic_load_n(&st.armed, __ATOMIC_SEQ_CST)) {
        ++st.dceEntries;
        ++st.dceUnclassified;
        __atomic_fetch_sub(&gDcnIrqActive[gpuIdx], 1u, __ATOMIC_RELEASE);
        return true;
    }

    bool fireVbl = false;
    uint32_t vblPipe = 0u;
    bool fireHpd = false;
    uint32_t hpdIdx = 0u;
    bool hpdShort = false;

    {
        rdna4_display_fast_txn lease(true);
        if (!lease.ok) {
            ++st.dceEntries;
            ++st.irqRefusals;
            __atomic_fetch_sub(&gDcnIrqActive[gpuIdx], 1u, __ATOMIC_RELEASE);
            return true;
        }
        const struct dcn41_irq evt = dcn41_ih_to_irq(clientId, srcId, srcData0);
        ++st.dceEntries;
        if (evt.kind == DCN41_IRQ_NONE) {
            ++st.dceUnclassified;
            __atomic_fetch_sub(&gDcnIrqActive[gpuIdx], 1u, __ATOMIC_RELEASE);
            return true;
        }
        st.tag = "irqack";
        if (dcn41_irq_ack(&st.d, evt) != DCN41_OK) {
            ++st.ackFailures;
        }
        if (evt.kind == DCN41_IRQ_VUPDATE_NO_LOCK && evt.inst < DCN41_NUM_PIPES) {
            ++st.dceVupdate[evt.inst];
            fireVbl = true;
            vblPipe = evt.inst;
        } else if ((evt.kind == DCN41_IRQ_HPD || evt.kind == DCN41_IRQ_HPD_RX) && evt.inst < DCN41_NUM_HPD) {
            fireHpd = true;
            hpdIdx = evt.inst;
            hpdShort = (evt.kind == DCN41_IRQ_HPD_RX);
        }
    }

    __atomic_fetch_sub(&gDcnIrqActive[gpuIdx], 1u, __ATOMIC_RELEASE);

    // Forward FB notifications strictly outside display lease and active-IRQ counter.
    if (fireVbl) {
        garnet_primary_fb_notify_vbl_for_gpu(gpuIdx, vblPipe);
    }
    if (fireHpd) {
        garnet_primary_fb_notify_hpd_for_gpu(gpuIdx, hpdIdx, hpdShort, true);
    }
    return true;
}

bool ihEntry(uint32_t clientId, uint32_t srcId, uint32_t srcData0) {
    if (clientId != DCN41_IH_CLIENT_DCE) return false;
    if (!gDcn.armed) {
        ++gDcn.dceEntries;
        ++gDcn.dceUnclassified;
        return true;
    }

    bool firePrimaryVbl = false;
    uint32_t primaryVblPipe = 0u;
    bool firePrimaryHpd = false;
    uint32_t primaryHpdIdx = 0u;
    bool primaryHpdShort = false;
    bool primaryHpdHigh = false;

    {
        rdna4_display_fast_txn lease(true);
        if (!lease.ok) {
            ++gDcn.dceEntries;
            ++gDcn.irqRefusals;
            __atomic_store_n(&gDcn.irqAckRecoveryNeeded, true, __ATOMIC_RELEASE);
            __atomic_store_n(&gDcn.hpdAckRecoveryNeeded, true, __ATOMIC_RELEASE);
            if (gDcn.irqRefusalLogs < 8u) {
                ++gDcn.irqRefusalLogs;
                RDNA4LOG("dcn-irq: skipped ack src=%u data=%08x (display lease busy)", srcId, srcData0);
            }
            return true;
        }

        const struct dcn41_irq evt = dcn41_ih_to_irq(clientId, srcId, srcData0);
        const uint64_t tsNs = now_ns();
        ++gDcn.dceEntries;
        if (gDcn.firstEntryNs == 0ull) gDcn.firstEntryNs = tsNs;
        gDcn.lastEntryNs = tsNs;

        if (evt.kind == DCN41_IRQ_NONE) {
            ++gDcn.dceUnclassified;
            if (gDcn.logBudget > 0u) {
                --gDcn.logBudget;
                RDNA4LOG("dcn-irq: unclassified DCE src=%u data=%08x", srcId, srcData0);
            }
            return true;
        }

        if (evt.kind < DCN41_IRQ_KIND_COUNT) ++gDcn.dceByKind[evt.kind];
        if (evt.kind == DCN41_IRQ_VUPDATE_NO_LOCK && evt.inst < DCN41_NUM_PIPES) {
            ++gDcn.dceVupdate[evt.inst];
        }
        if (evt.kind == DCN41_IRQ_VSTARTUP && evt.inst < DCN41_NUM_PIPES) {
            ++gDcn.dceVstartup[evt.inst];
        }

        if (gDcn.flipHeld && evt.kind == DCN41_IRQ_VUPDATE_NO_LOCK) {
            ++gDcn.heldFrames;
            if (gDcn.heldFrames > gDcn.heldFrameCap) {
                ++gDcn.watchdogRestores;
                RDNA4LOG("dcn-flip: irq watchdog triggered (%u > %u frames)",
                         gDcn.heldFrames, gDcn.heldFrameCap);
                flip_restore("interrupt watchdog");
            }
        }

        int ackRc = 0;
        if (__atomic_load_n(&gScan.active, __ATOMIC_ACQUIRE) == 0u || !scanIrq(evt, tsNs, &ackRc)) {
            gDcn.tag = "irqack";
            ackRc = dcn41_irq_ack(&gDcn.d, evt);
        }
        if (ackRc != DCN41_OK) {
            ++gDcn.ackFailures;
        } else if (evt.kind == DCN41_IRQ_VUPDATE_NO_LOCK) {
            __atomic_store_n(&gDcn.irqAckRecoveryNeeded, false, __ATOMIC_RELEASE);
        }

        if (gDcn.logBudget > 0u) {
            --gDcn.logBudget;
            RDNA4LOG("dcn-irq: kind=%u inst=%u src=%u data=%08x ack=%d seq=%llu ts=%llu",
                     evt.kind, evt.inst, srcId, srcData0, ackRc,
                     static_cast<unsigned long long>(gDcn.dceEntries),
                     static_cast<unsigned long long>(tsNs));
        }

        if (evt.kind == DCN41_IRQ_VUPDATE_NO_LOCK &&
            __atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) &&
            evt.inst == gDcn.primaryVblOtg) {
            if (rdna4vbl::record_irq(gDcn.primaryVblStorm, tsNs)) {
                struct dcn41_irq disableEvt { DCN41_IRQ_VUPDATE_NO_LOCK, gDcn.primaryVblOtg };
                __atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
                if (__atomic_load_n(&gScan.active, __ATOMIC_ACQUIRE) == 0u || disableEvt.inst != gScan.otg) {
                    gDcn.tag = "vblstorm";
                    (void)dcn41_irq_set(&gDcn.d, disableEvt, false);
                }
                RDNA4LOG("dcn-irq: primary VBL storm tripped (>%u/s on OTG %u); disabled hw IRQ",
                         rdna4vbl::kStormWindowMaxIrqs, disableEvt.inst);
            } else {
                firePrimaryVbl = true;
                primaryVblPipe = evt.inst;
            }
        }

        if ((evt.kind == DCN41_IRQ_HPD || evt.kind == DCN41_IRQ_HPD_RX) &&
            __atomic_load_n(&gDcn.primaryHpdEnabled, __ATOMIC_ACQUIRE) &&
            evt.inst < DCN41_NUM_HPD &&
            (evt.inst == gDcn.primaryHpdPin ||
             ((__atomic_load_n(&gDcn.primaryHpdMask, __ATOMIC_ACQUIRE) & (1u << evt.inst)) != 0u))) {
            if (ackRc == DCN41_OK) {
                __atomic_store_n(&gDcn.hpdAckRecoveryNeeded, false, __ATOMIC_RELEASE);
            }
            if (rdna4hpd::record_hpd_irq(gDcn.primaryHpdStorm[evt.inst], tsNs)) {
                struct dcn41_irq offHpd { DCN41_IRQ_HPD, evt.inst };
                struct dcn41_irq offRx { DCN41_IRQ_HPD_RX, evt.inst };
                const uint32_t nextMask =
                    __atomic_and_fetch(&gDcn.primaryHpdMask, ~(1u << evt.inst), __ATOMIC_ACQ_REL);
                if (nextMask == 0u) {
                    __atomic_store_n(&gDcn.primaryHpdEnabled, false, __ATOMIC_RELEASE);
                }
                gDcn.tag = "hpdstorm";
                (void)dcn41_irq_set(&gDcn.d, offHpd, false);
                (void)dcn41_irq_set(&gDcn.d, offRx, false);
                RDNA4LOG("dcn-irq: primary HPD storm tripped (>%u/s on HPD %u); disabled hw IRQ",
                         rdna4hpd::kHpdStormMaxIrqs, offHpd.inst);
            } else {
                const uint32_t statusWord = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4hpd::hpd_status_reg(evt.inst));
                firePrimaryHpd = true;
                primaryHpdIdx = evt.inst;
                primaryHpdShort = (evt.kind == DCN41_IRQ_HPD_RX);
                primaryHpdHigh = rdna4hpd::hpd_sense_delayed(statusWord);
            }
        }

        if (gDcn.srcEnabled && !gDcn.stormTripped &&
            __atomic_load_n(&gScan.active, __ATOMIC_ACQUIRE) == 0u &&
            !__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) &&
            (gDcn.dceEntries - gDcn.entriesAtEnable) > kDceStormCap) {
            struct dcn41_irq disableSrc { gDcn.srcKind, gDcn.srcInst };
            gDcn.tag = "stormoff";
            (void)dcn41_irq_set(&gDcn.d, disableSrc, false);
            gDcn.srcEnabled = false;
            gDcn.stormTripped = true;
            RDNA4LOG("dcn-irq: cumulative storm guard tripped (%llu > %llu) kind=%u inst=%u",
                     static_cast<unsigned long long>(gDcn.dceEntries - gDcn.entriesAtEnable),
                     static_cast<unsigned long long>(kDceStormCap),
                     disableSrc.kind, disableSrc.inst);
        }
    }

    if (firePrimaryVbl) garnet_primary_fb_notify_vbl(primaryVblPipe);
    if (firePrimaryHpd) garnet_primary_fb_notify_hpd(primaryHpdIdx, primaryHpdShort, primaryHpdHigh);
    return true;
}

// ---- the verbs ------------------------------------------------------------------------

static void ensure_dcn_bound() {
    if (gDcn.initStatus == 0xFFFFFFFFu && gDcn.owner) {
        (void)bind(gDcn.owner);
    }
}

uint32_t state(uint64_t selectorArg, uint64_t *replyWords, unsigned replyCap) {
    ensure_dcn_bound();

    rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
    if (lease.ok) {
        flip_restore_if_held("entry to dcnstate");
    } else if (gDcn.flipHeld) {
        RDNA4LOG("dcn-state: deferred held-flip restore due to active lease");
    }

    const int activeOtg = lit_otg();
    uint32_t ha = 0u, va = 0u, ht = 0u, vt = 0u, hf = 0u, hs = 0u, vf = 0u, vs = 0u;
    uint64_t pclkHz = 0ull;
    (void)rdna4lr_live(&gLr, &ha, &va, &ht, &vt, &hf, &hs, &vf, &vs, &pclkHz);
    if (activeOtg < 0 || !rdna4lr_dp_clock(&gLr, static_cast<uint32_t>(activeOtg), &pclkHz)) {
        pclkHz = 0ull;
    }
    dp_log_preflight(activeOtg >= 0 ? static_cast<uint32_t>(activeOtg) : rdna4dp::unknown,
                     { ha, va, ht, vt, pclkHz }, "query-current-raster");

    uint32_t frameNum = 0u;
    uint32_t syncStatus = 0u;
    uint32_t rasterPos = 0u;
    if (activeOtg >= 0) {
        const uint32_t pipe = static_cast<uint32_t>(activeOtg);
        (void)dcn41_otg_get_frame_count(&gDcn.d, pipe, &frameNum);
        struct dcn41_otg_irq_status irqSt {};
        if (dcn41_otg_irq_status(&gDcn.d, pipe, &irqSt) == DCN41_OK) syncStatus = irqSt.raw;
        struct dcn41_otg_position pos {};
        if (dcn41_otg_get_position(&gDcn.d, pipe, &pos) == DCN41_OK) {
            rasterPos = (pos.vertical_count << 16) | (pos.horizontal_count & 0xFFFFu);
        }
    }

    RDNA4LOG("dcn-state: armed=%d init=%u otg=%d frame=%u gss=%#010x pos=%#010x",
             gDcn.armed ? 1 : 0, gDcn.initStatus, activeOtg, frameNum, syncStatus, rasterPos);
    RDNA4LOG("dcn-state: allow ranges=%u writes=%llu(ok=%llu rej=%llu) reads=%llu "
             "reasons=%llu/%llu/%llu/%llu/%llu lastRej=%#010x(%s)",
             dcn41_allow_range_count(),
             static_cast<unsigned long long>(gDcn.allow.writes_seen),
             static_cast<unsigned long long>(gDcn.allow.allowed),
             static_cast<unsigned long long>(gDcn.allow.refused),
             static_cast<unsigned long long>(gDcn.allow.reads_seen),
             static_cast<unsigned long long>(gDcn.allow.by_reason[DCN41_ALLOW_UNARMED]),
             static_cast<unsigned long long>(gDcn.allow.by_reason[DCN41_ALLOW_WINDOW]),
             static_cast<unsigned long long>(gDcn.allow.by_reason[DCN41_ALLOW_INDIRECT]),
             static_cast<unsigned long long>(gDcn.allow.by_reason[DCN41_ALLOW_BLOCK]),
             static_cast<unsigned long long>(gDcn.allow.by_reason[DCN41_ALLOW_RANGE]),
             gDcn.allow.last_refused_abs,
             dcn41_allow_reason_name(static_cast<int>(gDcn.allow.last_refused_reason)));

    for (uint32_t idx = 0u; idx < gDcn.allow.n_allow_samples; ++idx) {
        RDNA4LOG("dcn-state: allow[%u] seq=%u %#010x=%#010x tag=%s",
                 idx, gDcn.allow.allow[idx].seq, gDcn.allow.allow[idx].abs_dword,
                 gDcn.allow.allow[idx].value, gDcn.allow.allow[idx].tag);
    }
    for (uint32_t idx = 0u; idx < gDcn.allow.n_refuse_samples; ++idx) {
        RDNA4LOG("dcn-state: refuse[%u] seq=%u %#010x=%#010x tag=%s reason=%s",
                 idx, gDcn.allow.refuse[idx].seq, gDcn.allow.refuse[idx].abs_dword,
                 gDcn.allow.refuse[idx].value, gDcn.allow.refuse[idx].tag,
                 dcn41_allow_reason_name(static_cast<int>(gDcn.allow.refuse[idx].reason)));
    }

    const uint64_t spanNs = (gDcn.lastEntryNs > gDcn.firstEntryNs)
        ? (gDcn.lastEntryNs - gDcn.firstEntryNs)
        : 0ull;
    RDNA4LOG("dcn-state: ih=%llu unclass=%llu rej=%llu ackErr=%llu span=%lluns "
             "vstart=%llu vupd=%llu pflip=%llu hpd=%llu hpdrx=%llu vline0=%llu outbox=%llu",
             static_cast<unsigned long long>(gDcn.dceEntries),
             static_cast<unsigned long long>(gDcn.dceUnclassified),
             static_cast<unsigned long long>(gDcn.irqRefusals),
             static_cast<unsigned long long>(gDcn.ackFailures),
             static_cast<unsigned long long>(spanNs),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_VSTARTUP]),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_VUPDATE_NO_LOCK]),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_PFLIP]),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_HPD]),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_HPD_RX]),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_VLINE0]),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_DMCUB_OUTBOX]));
    RDNA4LOG("dcn-state: vupd=[%llu,%llu,%llu,%llu] vstart=[%llu,%llu,%llu,%llu] "
             "src=%u(k=%u,i=%u) storm=%u priVbl=%u(otg=%u,storm=%u)",
             static_cast<unsigned long long>(gDcn.dceVupdate[0]),
             static_cast<unsigned long long>(gDcn.dceVupdate[1]),
             static_cast<unsigned long long>(gDcn.dceVupdate[2]),
             static_cast<unsigned long long>(gDcn.dceVupdate[3]),
             static_cast<unsigned long long>(gDcn.dceVstartup[0]),
             static_cast<unsigned long long>(gDcn.dceVstartup[1]),
             static_cast<unsigned long long>(gDcn.dceVstartup[2]),
             static_cast<unsigned long long>(gDcn.dceVstartup[3]),
             gDcn.srcEnabled ? 1u : 0u, gDcn.srcKind, gDcn.srcInst,
             gDcn.stormTripped ? 1u : 0u, gDcn.primaryVblEnabled ? 1u : 0u,
             gDcn.primaryVblOtg, gDcn.primaryVblStorm.tripped ? 1u : 0u);

    scanLogState();

    if (selectorArg == 1ull) {
        struct dcn41_allow_state probe {};
        const uint32_t dwords = static_cast<uint32_t>(gDcn.dev ? gDcn.dev->rmmioSize / 4 : 0);
        const int initRc = dcn41_allow_init(&probe, gDcn.seg, dwords);
        const uint32_t legalAddr = gDcn.seg[2] + 0x1b88u;
        const uint32_t smuAddr = 0x00016282u;
        const uint32_t indAddr = 0x0000000eu;
        const uint32_t strayAddr = 0x0000a000u;
        const bool okLegal = dcn41_allow_write(&probe, legalAddr, 0u, "selftest");
        const bool okSmu = dcn41_allow_write(&probe, smuAddr, 0u, "selftest");
        const bool okInd = dcn41_allow_write(&probe, indAddr, 0u, "selftest");
        const bool okStray = dcn41_allow_write(&probe, strayAddr, 0u, "selftest");
        RDNA4LOG("dcn-selftest: rc=%s legal=%u smu=%u ind=%u stray=%u allow=%llu ref=%llu(%llu/%llu/%llu)",
                 dcn41_allow_reason_name(initRc), okLegal ? 1u : 0u, okSmu ? 1u : 0u,
                 okInd ? 1u : 0u, okStray ? 1u : 0u,
                 static_cast<unsigned long long>(probe.allowed),
                 static_cast<unsigned long long>(probe.refused),
                 static_cast<unsigned long long>(probe.by_reason[DCN41_ALLOW_INDIRECT]),
                 static_cast<unsigned long long>(probe.by_reason[DCN41_ALLOW_BLOCK]),
                 static_cast<unsigned long long>(probe.by_reason[DCN41_ALLOW_RANGE]));
        if (replyWords && replyCap > 12u) {
            replyWords[12] = (okLegal ? 1ull : 0ull) | (okSmu ? 2ull : 0ull) |
                             (okInd ? 4ull : 0ull) | (okStray ? 8ull : 0ull);
        }
    }

    if (replyWords) {
        const uint64_t fields[12] = {
            gDcn.armed ? 1ull : 0ull,
            gDcn.initStatus,
            static_cast<uint64_t>(static_cast<int64_t>(activeOtg)),
            frameNum,
            syncStatus,
            gDcn.dceEntries,
            gDcn.dceByKind[DCN41_IRQ_VSTARTUP],
            gDcn.dceByKind[DCN41_IRQ_VUPDATE_NO_LOCK],
            spanNs,
            gDcn.allow.allowed,
            gDcn.allow.refused,
            (static_cast<uint64_t>(gDcn.srcEnabled) << 8) |
                (static_cast<uint64_t>(gDcn.srcKind) << 4) |
                static_cast<uint64_t>(gDcn.srcInst),
        };
        for (unsigned idx = 0u; idx < 12u && idx < replyCap; ++idx) {
            replyWords[idx] = fields[idx];
        }
    }
    return gDcn.armed ? 0u : (gDcn.initStatus == 0xFFFFFFFFu ? 1u : gDcn.initStatus);
}

uint32_t vbl(uint64_t arg, uint64_t *out, unsigned outCount) {
    rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
    if (!lease.ok) {
        if (out && outCount > 0u) out[0] = 0u;
        return static_cast<uint32_t>(kIOReturnNotPermitted);
    }
    ensure_dcn_bound();
    flip_restore_if_held("entry to dcnvbl");

    if (!gDcn.armed) {
        RDNA4LOG("dcn-vbl: display layer unarmed (status=%u)", gDcn.initStatus);
        if (out && outCount > 0u) out[0] = 0u;
        return gDcn.initStatus;
    }
    if (arg > 2ull) {
        RDNA4LOG("dcn-vbl: invalid selector %llu", static_cast<unsigned long long>(arg));
        return 2u;
    }

    if (gDcn.srcEnabled) {
        struct dcn41_irq offEvt { gDcn.srcKind, gDcn.srcInst };
        gDcn.tag = "irqoff";
        const int offRc = dcn41_irq_set(&gDcn.d, offEvt, false);
        RDNA4LOG("dcn-vbl: disabled kind=%u inst=%u rc=%d", offEvt.kind, offEvt.inst, offRc);
        gDcn.srcEnabled = false;
        if (offEvt.kind == DCN41_IRQ_VUPDATE_NO_LOCK && offEvt.inst == gDcn.primaryVblOtg) {
            __atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
        }
    }
    if (arg == 0ull && __atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE)) {
        struct dcn41_irq offEvt { DCN41_IRQ_VUPDATE_NO_LOCK, gDcn.primaryVblOtg };
        gDcn.tag = "irqoff";
        (void)dcn41_irq_set(&gDcn.d, offEvt, false);
        __atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
    }

    const int activeOtg = lit_otg();
    uint32_t gssPre = 0u;
    uint32_t gssPost = 0u;
    uint32_t frameNum = 0u;
    int irqRc = 0;

    if (activeOtg >= 0) {
        const uint32_t pipe = static_cast<uint32_t>(activeOtg);
        struct dcn41_otg_irq_status irqSt {};
        if (dcn41_otg_irq_status(&gDcn.d, pipe, &irqSt) == DCN41_OK) gssPre = irqSt.raw;
        (void)dcn41_otg_get_frame_count(&gDcn.d, pipe, &frameNum);
    }

    if (arg == 0ull) {
        gDcn.stormTripped = false;
        RDNA4LOG("dcn-vbl: disabled all sources otg=%d gss=%#010x frame=%u total=%llu",
                 activeOtg, gssPre, frameNum, static_cast<unsigned long long>(gDcn.dceEntries));
    } else {
        if (activeOtg < 0) {
            RDNA4LOG("dcn-vbl: no active OTG to arm");
            return 3u;
        }
        struct dcn41_irq onEvt {
            static_cast<uint8_t>(arg == 1ull ? DCN41_IRQ_VUPDATE_NO_LOCK : DCN41_IRQ_VSTARTUP),
            static_cast<uint8_t>(activeOtg)
        };
        gDcn.firstEntryNs = 0ull;
        gDcn.lastEntryNs = 0ull;
        gDcn.entriesAtEnable = gDcn.dceEntries;
        gDcn.logBudget = kDceLogBudget;
        gDcn.tag = "irqset";
        irqRc = dcn41_irq_set(&gDcn.d, onEvt, true);

        struct dcn41_otg_irq_status irqSt {};
        if (dcn41_otg_irq_status(&gDcn.d, static_cast<uint32_t>(activeOtg), &irqSt) == DCN41_OK) {
            gssPost = irqSt.raw;
        }
        if (irqRc == DCN41_OK) {
            gDcn.srcEnabled = true;
            gDcn.srcKind = onEvt.kind;
            gDcn.srcInst = onEvt.inst;
            gDcn.enabledAtNs = now_ns();
            gDcn.stormTripped = false;
        }
        RDNA4LOG("dcn-vbl: armed kind=%u(%s) otg=%d rc=%d gss=%#010x->%#010x en=%u/%u frame=%u base=%llu",
                 onEvt.kind, arg == 1ull ? "VUPDATE_NO_LOCK" : "VSTARTUP", activeOtg, irqRc,
                 gssPre, gssPost, irqSt.vstartup_int_en, irqSt.vupdate_no_lock_int_en,
                 frameNum, static_cast<unsigned long long>(gDcn.entriesAtEnable));
    }

    if (out) {
        if (outCount > 0u) out[0] = gDcn.armed ? 1u : 0u;
        if (outCount > 1u) out[1] = static_cast<uint64_t>(static_cast<int64_t>(irqRc));
        if (outCount > 2u) out[2] = static_cast<uint64_t>(static_cast<int64_t>(activeOtg));
        if (outCount > 3u) out[3] = frameNum;
        if (outCount > 4u) out[4] = gssPre;
        if (outCount > 5u) out[5] = gssPost;
        if (outCount > 6u) out[6] = gDcn.dceEntries;
        if (outCount > 7u) out[7] = gDcn.entriesAtEnable;
        if (outCount > 8u) out[8] = gDcn.allow.allowed;
        if (outCount > 9u) out[9] = gDcn.allow.refused;
        if (outCount > 10u) out[10] = gDcn.allow.last_refused_abs;
        if (outCount > 11u) {
            out[11] = (static_cast<uint64_t>(gDcn.srcEnabled) << 8) |
                      (static_cast<uint64_t>(gDcn.srcKind) << 4) |
                      static_cast<uint64_t>(gDcn.srcInst);
        }
        if (outCount > 12u) out[12] = gDcn.srcEnabled ? gDcn.enabledAtNs : 0ull;
    }
    return (irqRc == DCN41_OK) ? 0u : (0x80u | (static_cast<uint32_t>(-irqRc) & 0x7fu));
}

bool primaryVblIrqSet(GarnetDriver *owner, uint32_t otg, bool enable) {
    if (otg >= DCN41_NUM_PIPES) return false;
    if (enable) {
        if (!owner || !owner->interruptsArmed()) return false;
        if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && bind(owner) != 0u) return false;
        if (__atomic_load_n(&gDcn.primaryVblStorm.tripped, __ATOMIC_ACQUIRE)) return false;
        if (__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) && gDcn.primaryVblOtg == otg) {
            return true;
        }
    } else {
        if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return false;
        if (!__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE)) return true;
    }

    auto vupdateSharedByPeer = [](uint32_t pipe) -> bool {
        if (__atomic_load_n(&gScan.active, __ATOMIC_ACQUIRE) != 0u && pipe == gScan.otg) return true;
        if (gDcn.srcEnabled && gDcn.srcKind == DCN41_IRQ_VUPDATE_NO_LOCK && gDcn.srcInst == pipe) {
            return true;
        }
        return false;
    };

    for (uint32_t retry = 0u; retry < 25u; ++retry) {
        rdna4_display_fast_txn lease(false);
        if (!lease.ok) {
            IODelay(100u);
            continue;
        }

        if (enable) {
            if (__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) && gDcn.primaryVblOtg != otg) {
                const uint8_t oldPipe = gDcn.primaryVblOtg;
                __atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
                if (!vupdateSharedByPeer(oldPipe)) {
                    gDcn.tag = "pvbloff";
                    (void)dcn41_irq_set(&gDcn.d, dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, oldPipe }, false);
                }
            }
            rdna4vbl::reset_storm(gDcn.primaryVblStorm);
            if (!vupdateSharedByPeer(otg)) {
                gDcn.tag = "pvblon";
                const int rc = dcn41_irq_set(
                    &gDcn.d, dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, static_cast<uint8_t>(otg) }, true);
                if (rc != DCN41_OK) return false;
            }
            __atomic_store_n(&gDcn.irqAckRecoveryNeeded, false, __ATOMIC_RELEASE);
            gDcn.primaryVblOtg = static_cast<uint8_t>(otg);
            __atomic_store_n(&gDcn.primaryVblEnabled, true, __ATOMIC_RELEASE);
            return true;
        }

        if (__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE)) {
            const uint8_t curPipe = gDcn.primaryVblOtg;
            __atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
            if (!vupdateSharedByPeer(curPipe)) {
                gDcn.tag = "pvbloff";
                const int rc = dcn41_irq_set(
                    &gDcn.d, dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, curPipe }, false);
                return rc == DCN41_OK;
            }
        }
        return true;
    }

    RDNA4LOG("dcn-vbl: primaryVblIrqSet(otg=%u, en=%u) lease timeout", otg, enable ? 1u : 0u);
    return false;
}

bool primaryVblIrqActive() {
    return __atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&gDcn.primaryVblStorm.tripped, __ATOMIC_ACQUIRE);
}

void recoverVupdateAckUnderTxn(uint32_t pipeIdx, bool verifyPending) {
    if (pipeIdx >= DCN41_NUM_PIPES) return;
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return;
    if (!rdna4displaytxn::held()) return;

    bool shouldAck = __atomic_load_n(&gDcn.irqAckRecoveryNeeded, __ATOMIC_ACQUIRE);
    if (!shouldAck && verifyPending) {
        struct dcn41_otg_irq_status irqSt {};
        if (dcn41_otg_irq_status(&gDcn.d, pipeIdx, &irqSt) == DCN41_OK &&
            irqSt.vupdate_no_lock_int_en && irqSt.vupdate_no_lock_int_status) {
            shouldAck = true;
        }
    }
    if (!shouldAck) return;

    struct dcn41_irq evt { DCN41_IRQ_VUPDATE_NO_LOCK, static_cast<uint8_t>(pipeIdx) };
    gDcn.tag = "irqrecov";
    if (dcn41_irq_ack(&gDcn.d, evt) == DCN41_OK) {
        __atomic_store_n(&gDcn.irqAckRecoveryNeeded, false, __ATOMIC_RELEASE);
        if (verifyPending) {
            RDNA4LOG("dcn-irq: cleared latched VUPDATE_NO_LOCK on OTG %u", pipeIdx);
        }
    }
}

bool vupdateHealNeeded() {
    return __atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&gDcn.irqAckRecoveryNeeded, __ATOMIC_ACQUIRE);
}

uint32_t healLatchedVupdateBeforeRelease() {
    if (!vupdateHealNeeded() || !rdna4displaytxn::held()) return 0u;

    uint32_t targetPipes[2];
    uint32_t pipeCount = 0u;
    if (__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) &&
        gDcn.primaryVblOtg < DCN41_NUM_PIPES) {
        targetPipes[pipeCount++] = gDcn.primaryVblOtg;
    }
    if (gDcn.srcEnabled && gDcn.srcKind == DCN41_IRQ_VUPDATE_NO_LOCK &&
        gDcn.srcInst < DCN41_NUM_PIPES) {
        if (pipeCount == 0u || targetPipes[0] != gDcn.srcInst) {
            targetPipes[pipeCount++] = gDcn.srcInst;
        }
    }

    uint32_t recovered = 0u;
    for (uint32_t idx = 0u; idx < pipeCount; ++idx) {
        const uint32_t pipe = targetPipes[idx];
        if (idx > 0u) __atomic_store_n(&gDcn.irqAckRecoveryNeeded, true, __ATOMIC_RELEASE);
        IOLock *scanLk = (__atomic_load_n(&gScan.active, __ATOMIC_ACQUIRE) != 0u && pipe == gScan.otg)
            ? gScan.lock
            : nullptr;
        if (scanLk) IOLockLock(scanLk);
        const bool pendingBefore = __atomic_load_n(&gDcn.irqAckRecoveryNeeded, __ATOMIC_ACQUIRE);
        recoverVupdateAckUnderTxn(pipe, false);
        if (pendingBefore && !__atomic_load_n(&gDcn.irqAckRecoveryNeeded, __ATOMIC_ACQUIRE)) {
            ++recovered;
        }
        if (scanLk) IOLockUnlock(scanLk);
    }
    if (__atomic_load_n(&gDcn.hpdAckRecoveryNeeded, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&gDcn.primaryHpdEnabled, __ATOMIC_ACQUIRE)) {
        const uint32_t armedMask = __atomic_load_n(&gDcn.primaryHpdMask, __ATOMIC_ACQUIRE);
        gDcn.tag = "hpdheal";
        for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
            if ((armedMask & (1u << p)) == 0u) continue;
            const uint32_t st = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4hpd::hpd_status_reg(p));
            if (st != 0xffffffffu && (st & rdna4hpd::kHpdAnyIrqStatusMask) != 0u) {
                const uint8_t pin = static_cast<uint8_t>(p);
                (void)dcn41_irq_ack(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD, pin });
                (void)dcn41_irq_ack(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD_RX, pin });
            }
        }
        __atomic_store_n(&gDcn.hpdAckRecoveryNeeded, false, __ATOMIC_RELEASE);
    }
    return recovered;
}

void primaryVblRecoverAckIfNeeded(uint32_t otg) {
    if (otg >= DCN41_NUM_PIPES) return;
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return;
    rdna4_display_fast_txn lease(false);
    if (!lease.ok) return;
    IOLock *scanLk = (__atomic_load_n(&gScan.active, __ATOMIC_ACQUIRE) != 0u && otg == gScan.otg)
        ? gScan.lock
        : nullptr;
    if (scanLk) IOLockLock(scanLk);
    recoverVupdateAckUnderTxn(otg, true);
    if (scanLk) IOLockUnlock(scanLk);
}

bool primaryHpdIrqSet(GarnetDriver *owner, uint32_t hpd, bool enable) {
    if (hpd >= DCN41_NUM_HPD) return false;
    uint32_t allDestMask = 0u;
    for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
        allDestMask |= rdna4hpd::hpd_interrupt_dest_mask(p);
    }

    if (enable) {
        if (!owner || !owner->interruptsArmed()) return false;
        if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && bind(owner) != 0u) return false;
        if (__atomic_load_n(&gDcn.primaryHpdStorm[hpd].tripped, __ATOMIC_ACQUIRE)) return false;
        uint32_t eligibleMask = 0u;
        for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
            if (!__atomic_load_n(&gDcn.primaryHpdStorm[p].tripped, __ATOMIC_ACQUIRE)) {
                eligibleMask |= (1u << p);
            }
        }
        if (__atomic_load_n(&gDcn.primaryHpdEnabled, __ATOMIC_ACQUIRE) &&
            (__atomic_load_n(&gDcn.primaryHpdMask, __ATOMIC_ACQUIRE) == eligibleMask)) {
            const uint32_t routeVal = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4hpd::kSeg2HpdInterruptDest);
            if (routeVal != 0xffffffffu && (routeVal & allDestMask) == 0u) {
                gDcn.primaryHpdPin = static_cast<uint8_t>(hpd);
                return true;
            }
        }
    } else {
        if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return false;
        if (!__atomic_load_n(&gDcn.primaryHpdEnabled, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&gDcn.primaryHpdMask, __ATOMIC_ACQUIRE) == 0u) {
            return true;
        }
    }

    for (uint32_t retry = 0u; retry < 25u; ++retry) {
        rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
        if (!lease.ok) {
            IODelay(100u);
            continue;
        }

        if (enable) {
            // K-P1-6: Route ALL 4 HPD pins (0..3) to host IH instead of firmware DMCUB
            // so hotplug on ports 1..3 (after headless boot or dual-display) delivers IH IRQs.
            const uint32_t destReg = gDcn.seg[2] + rdna4hpd::kSeg2HpdInterruptDest;
            const uint32_t beforeDest = dcn_rreg(&gDcn, destReg);
            uint32_t afterDest = beforeDest;
            if (beforeDest != 0xffffffffu && (beforeDest & allDestMask) != 0u) {
                gDcn.tag = "phpdrt";
                dcn_wreg(&gDcn, destReg, beforeDest & ~allDestMask);
                afterDest = dcn_rreg(&gDcn, destReg);
            }
            const bool routedHost = (afterDest != 0xffffffffu) && ((afterDest & allDestMask) == 0u);
            RDNA4LOG("dcn-hpd: HPD[0..3] dest %#010x->%#010x host=%u primary=%u",
                     beforeDest, afterDest, routedHost ? 1u : 0u, hpd);

            uint32_t armedMask = 0u;
            for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
                if (__atomic_load_n(&gDcn.primaryHpdStorm[p].tripped, __ATOMIC_ACQUIRE)) {
                    continue;
                }
                rdna4hpd::reset_hpd_storm(gDcn.primaryHpdStorm[p]);
                const uint8_t pin = static_cast<uint8_t>(p);
                gDcn.tag = "phpdon";
                if (dcn41_irq_set(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD, pin }, true) != DCN41_OK) {
                    continue;
                }
                gDcn.tag = "phpdrx";
                if (dcn41_irq_set(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD_RX, pin }, true) != DCN41_OK) {
                    gDcn.tag = "phpdoff";
                    (void)dcn41_irq_set(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD, pin }, false);
                    continue;
                }
                armedMask |= (1u << p);
            }
            if (armedMask == 0u) {
                return false;
            }
            __atomic_store_n(&gDcn.hpdAckRecoveryNeeded, false, __ATOMIC_RELEASE);
            gDcn.primaryHpdPin = static_cast<uint8_t>(hpd);
            __atomic_store_n(&gDcn.primaryHpdMask, armedMask, __ATOMIC_RELEASE);
            __atomic_store_n(&gDcn.primaryHpdEnabled, true, __ATOMIC_RELEASE);
            return true;
        }

        const uint8_t pin = static_cast<uint8_t>(hpd);
        const uint32_t nextMask =
            __atomic_and_fetch(&gDcn.primaryHpdMask, ~(1u << pin), __ATOMIC_ACQ_REL);
        if (nextMask == 0u) {
            __atomic_store_n(&gDcn.primaryHpdEnabled, false, __ATOMIC_RELEASE);
        }
        gDcn.tag = "phpdoff";
        const int rc1 = dcn41_irq_set(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD, pin }, false);
        const int rc2 = dcn41_irq_set(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD_RX, pin }, false);
        return (rc1 == DCN41_OK) && (rc2 == DCN41_OK);
    }

    RDNA4LOG("dcn-hpd: primaryHpdIrqSet(hpd=%u, en=%u) lease timeout", hpd, enable ? 1u : 0u);
    return false;
}

void primaryHpdRecoverAck(uint32_t hpd) {
    if (hpd >= DCN41_NUM_HPD) return;
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return;
    rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
    if (!lease.ok) return;

    bool shouldAck = __atomic_load_n(&gDcn.hpdAckRecoveryNeeded, __ATOMIC_ACQUIRE);
    if (!shouldAck) {
        const uint32_t statusWord = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4hpd::hpd_status_reg(hpd));
        if (statusWord != 0xffffffffu && (statusWord & rdna4hpd::kHpdAnyIrqStatusMask) != 0u) {
            shouldAck = true;
        }
    }
    if (!shouldAck) return;

    const uint8_t pin = static_cast<uint8_t>(hpd);
    gDcn.tag = "hpdrecov";
    (void)dcn41_irq_ack(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD, pin });
    (void)dcn41_irq_ack(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD_RX, pin });
    __atomic_store_n(&gDcn.hpdAckRecoveryNeeded, false, __ATOMIC_RELEASE);
}

void primaryHpdShutdown() {
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return;
    for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
        (void)primaryHpdIrqSet(nullptr, p, false);
    }
    __atomic_store_n(&gDcn.primaryHpdMask, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcn.primaryHpdEnabled, false, __ATOMIC_RELEASE);
}

void primaryVblShutdown() {
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return;
    primaryHpdShutdown();
    (void)primaryVblIrqSet(nullptr, gDcn.primaryVblOtg, false);
    __atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcn.armed, false, __ATOMIC_RELEASE);
}

uint32_t flip(uint64_t arg, uint64_t *out, unsigned outCount) {
    rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
    if (!lease.ok) {
        if (out && outCount > 0u) out[0] = 0u;
        return static_cast<uint32_t>(kIOReturnNotPermitted);
    }
    ensure_dcn_bound();
    flip_restore_if_held("entry to dcnflip");

    uint64_t readbackMc = 0ull;
    uint32_t status = 0u;
    uint32_t crcBaseRg = 0u, crcBaseB = 0u, crcBase2Rg = 0u, crcBase2B = 0u;
    uint32_t crcTestRg = 0u, crcTestB = 0u, crcTest2Rg = 0u, crcTest2B = 0u;
    uint32_t crcRestRg = 0u, crcRestB = 0u;
    uint32_t witnessBits = 0u;

    if (!gDcn.armed) {
        RDNA4LOG("dcn-flip: display layer unarmed (status=%u)", gDcn.initStatus);
        status = gDcn.initStatus ? gDcn.initStatus : 1u;
    } else if (arg == 0ull) {
        if (gDcn.flipPrepared) flip_restore("explicit dcnflip 0");
        scanEscape("explicit dcnflip 0");
        (void)dcn41_hubp_read_primary_addr(&gDcn.d, gDcn.flipHubp, &readbackMc);
        RDNA4LOG("dcn-flip: restore-only cur=%#llx console=%#llx held=%d in=%llu out=%llu wd=%llu",
                 static_cast<unsigned long long>(readbackMc),
                 static_cast<unsigned long long>(gDcn.origMc),
                 gDcn.flipHeld ? 1 : 0,
                 static_cast<unsigned long long>(gDcn.flipsIn),
                 static_cast<unsigned long long>(gDcn.flipsOut),
                 static_cast<unsigned long long>(gDcn.watchdogRestores));
    } else if (arg > 30ull) {
        RDNA4LOG("dcn-flip: hold %llu s exceeds 30 s limit", static_cast<unsigned long long>(arg));
        status = 0x20u;
    } else {
        const uint32_t holdMs = (arg == 1ull) ? 0u : static_cast<uint32_t>(arg) * 1000u;
        status = flip_prepare();
        if (status == 0u) {
            bool otgOn = false;
            uint32_t actW = 0u;
            uint32_t actH = 0u;
            (void)dcn41_otg_get_active_size(&gDcn.d, gDcn.flipOtg, &otgOn, &actW, &actH);
            if (!otgOn || actW == 0u || actH == 0u) {
                RDNA4LOG("dcn-flip: OTG %u inactive", gDcn.flipOtg);
                status = 0x21u;
            } else {
                crc_enable(gDcn.flipOtg, actW, actH);
                wait_frames(gDcn.flipOtg, 3u);
                crc_read(gDcn.flipOtg, &crcBaseRg, &crcBaseB);
                wait_frames(gDcn.flipOtg, 2u);
                crc_read(gDcn.flipOtg, &crcBase2Rg, &crcBase2B);

                gDcn.heldFrames = 0u;
                gDcn.heldFrameCap = (holdMs + 4000u) / 16u;
                {
                    struct dcn41_irq vupdEvt {
                        static_cast<uint8_t>(DCN41_IRQ_VUPDATE_NO_LOCK),
                        static_cast<uint8_t>(gDcn.flipOtg)
                    };
                    gDcn.tag = "irqset";
                    (void)dcn41_irq_set(&gDcn.d, vupdEvt, true);
                    gDcn.srcEnabled = true;
                    gDcn.srcKind = vupdEvt.kind;
                    gDcn.srcInst = vupdEvt.inst;
                }

                clock_sec_t sec0 = 0, sec1 = 0;
                clock_nsec_t nsec0 = 0, nsec1 = 0;
                bool pendingNow = false;
                bool pendingLater = false;
                uint64_t earliestMc = 0ull;

                gDcn.flipHeld = true;
                clock_get_calendar_nanotime(&sec0, &nsec0);
                status = static_cast<uint32_t>(static_cast<int32_t>(-flip_program(gDcn.testMc, "flipin")));
                ++gDcn.flipsIn;
                (void)dcn41_hubp_is_flip_pending(&gDcn.d, gDcn.flipHubp, &pendingNow, &earliestMc);
                RDNA4LOG("dcn-flip: flip-in mc=%#llx wall=%llu.%09u st=%u pend=%d hold=%ums cap=%u",
                         static_cast<unsigned long long>(gDcn.testMc),
                         static_cast<unsigned long long>(sec0), static_cast<unsigned>(nsec0),
                         status, pendingNow ? 1 : 0, holdMs, gDcn.heldFrameCap);

                wait_frames(gDcn.flipOtg, 2u);
                (void)dcn41_hubp_is_flip_pending(&gDcn.d, gDcn.flipHubp, &pendingLater, &earliestMc);
                crc_read(gDcn.flipOtg, &crcTestRg, &crcTestB);
                wait_frames(gDcn.flipOtg, 2u);
                crc_read(gDcn.flipOtg, &crcTest2Rg, &crcTest2B);

                for (uint32_t elapsed = 0u; elapsed < holdMs && gDcn.flipHeld; elapsed += 250u) {
                    IOSleep(250u);
                }

                const uint32_t framesCounted = gDcn.heldFrames;
                flip_restore(arg == 1ull ? "single-frame flip" : "hold complete");
                clock_get_calendar_nanotime(&sec1, &nsec1);
                wait_frames(gDcn.flipOtg, 3u);
                crc_read(gDcn.flipOtg, &crcRestRg, &crcRestB);
                (void)dcn41_hubp_read_primary_addr(&gDcn.d, gDcn.flipHubp, &readbackMc);

                {
                    struct dcn41_irq offEvt { gDcn.srcKind, gDcn.srcInst };
                    gDcn.tag = "irqoff";
                    (void)dcn41_irq_set(&gDcn.d, offEvt, false);
                    gDcn.srcEnabled = false;
                }
                crc_disable(gDcn.flipOtg);

                witnessBits = (pendingNow ? 1u : 0u) |
                              (pendingLater ? 0u : 2u) |
                              ((earliestMc == gDcn.testMc) ? 4u : 0u) |
                              ((readbackMc == gDcn.origMc) ? 8u : 0u) |
                              (((crcBaseRg != crcTestRg) || (crcBaseB != crcTestB)) ? 16u : 0u) |
                              (((crcRestRg == crcBaseRg) && (crcRestB == crcBaseB)) ? 32u : 0u) |
                              (((crcBaseRg == crcBase2Rg) && (crcBaseB == crcBase2B)) ? 64u : 0u);

                RDNA4LOG("dcn-flip: window %llu.%09u->%llu.%09u hold=%ums frames=%u",
                         static_cast<unsigned long long>(sec0), static_cast<unsigned>(nsec0),
                         static_cast<unsigned long long>(sec1), static_cast<unsigned>(nsec1),
                         holdMs, framesCounted);
                RDNA4LOG("dcn-flip: crc base=%08x/%08x,%08x/%08x test=%08x/%08x,%08x/%08x rest=%08x/%08x",
                         crcBaseRg, crcBaseB, crcBase2Rg, crcBase2B,
                         crcTestRg, crcTestB, crcTest2Rg, crcTest2B, crcRestRg, crcRestB);
                RDNA4LOG("dcn-flip: witness=%#x plane=%#llx orig=%#llx allow=%llu ref=%llu",
                         witnessBits, static_cast<unsigned long long>(readbackMc),
                         static_cast<unsigned long long>(gDcn.origMc),
                         static_cast<unsigned long long>(gDcn.allow.allowed),
                         static_cast<unsigned long long>(gDcn.allow.refused));

                if (readbackMc != gDcn.origMc) {
                    RDNA4LOG("dcn-flip: plane restore mismatch; retrying");
                    flip_restore("restore retry");
                    (void)dcn41_hubp_read_primary_addr(&gDcn.d, gDcn.flipHubp, &readbackMc);
                    RDNA4LOG("dcn-flip: post-retry plane=%#llx", static_cast<unsigned long long>(readbackMc));
                }
            }
        }
    }

    if (out) {
        if (outCount > 0u) out[0] = gDcn.armed ? 1u : 0u;
        if (outCount > 1u) out[1] = status;
        if (outCount > 2u) out[2] = static_cast<uint64_t>(gDcn.flipOtg) | (static_cast<uint64_t>(gDcn.flipHubp) << 8);
        if (outCount > 3u) out[3] = gDcn.origMc;
        if (outCount > 4u) out[4] = gDcn.testMc;
        if (outCount > 5u) out[5] = witnessBits;
        if (outCount > 6u) out[6] = static_cast<uint64_t>(crcBaseRg) | (static_cast<uint64_t>(crcBaseB) << 32);
        if (outCount > 7u) out[7] = static_cast<uint64_t>(crcTestRg) | (static_cast<uint64_t>(crcTestB) << 32);
        if (outCount > 8u) out[8] = static_cast<uint64_t>(crcRestRg) | (static_cast<uint64_t>(crcRestB) << 32);
        if (outCount > 9u) out[9] = gDcn.allow.allowed;
        if (outCount > 10u) out[10] = gDcn.allow.refused;
        if (outCount > 11u) {
            out[11] = static_cast<uint64_t>(gDcn.fbWidth) |
                      (static_cast<uint64_t>(gDcn.fbHeight) << 16) |
                      (static_cast<uint64_t>(gDcn.fbPitchPx) << 32) |
                      (static_cast<uint64_t>(gDcn.fbPixFmt) << 48);
        }
        if (outCount > 12u) out[12] = readbackMc;
    }
    return status;
}

uint32_t mode(uint64_t arg, uint64_t *out, unsigned outCount) {
    rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
    if (!lease.ok) {
        if (out && outCount > 0u) out[0] = 0u;
        return static_cast<uint32_t>(kIOReturnNotPermitted);
    }
    ensure_dcn_bound();
    flip_restore_if_held("entry to dcnmode");

    struct dcn41_otg_timing snapBefore {};
    struct dcn41_otg_timing snapAfter {};
    struct dcn41_timing_decoded decBefore {};
    struct dcn41_timing_decoded decAfter {};
    uint32_t status = 0u;
    uint32_t diffCount = 0xFFFFFFFFu;
    uint32_t frameStart = 0u;
    uint32_t frameEnd = 0u;
    uint32_t stallCount = 0u;
    uint64_t mhzBefore = 0ull;
    uint64_t mhzDuring = 0ull;
    uint64_t mhzAfter = 0ull;
    const bool deltaMode = (arg >= 101ull && arg <= 130ull);
    int activeOtg = -1;

    do {
        if (!gDcn.armed) {
            RDNA4LOG("dcn-mode: display layer unarmed (status=%u)", gDcn.initStatus);
            status = gDcn.initStatus ? gDcn.initStatus : 1u;
            break;
        }
        if (arg > 30ull && !deltaMode) {
            RDNA4LOG("dcn-mode: invalid arg %llu", static_cast<unsigned long long>(arg));
            status = 0x20u;
            break;
        }
        activeOtg = lit_otg();
        if (activeOtg < 0) {
            RDNA4LOG("dcn-mode: no active OTG");
            status = 2u;
            break;
        }
        const uint32_t pipe = static_cast<uint32_t>(activeOtg);
        const uint32_t dwellMs = deltaMode
            ? static_cast<uint32_t>(arg - 100ull) * 1000u
            : ((arg <= 1ull) ? 0u : static_cast<uint32_t>(arg) * 1000u);

        if (dcn41_otg_read_timing(&gDcn.d, pipe, &snapBefore) != DCN41_OK) {
            RDNA4LOG("dcn-mode: failed to read OTG %u timing", pipe);
            status = 3u;
            break;
        }
        dcn41_otg_timing_decode(&snapBefore, &decBefore);

        if (!gDcn.goldenValid) {
            gDcn.golden = snapBefore;
            gDcn.goldenValid = true;
            RDNA4LOG("dcn-mode: saved baseline timing snapshot (OTG %u)", pipe);
        }

        RDNA4LOG("dcn-mode: OTG%u %ux%u tot=%ux%u sync=%u/%u blank=%u..%u/%u..%u vsu=%u vupd=%u/%u vrdy=%u en=%u lk=%u fc=%u",
                 pipe, decBefore.h_active, decBefore.v_active, decBefore.h_total, decBefore.v_total,
                 decBefore.h_sync_width, decBefore.v_sync_width, decBefore.h_blank_start,
                 decBefore.h_blank_end, decBefore.v_blank_start, decBefore.v_blank_end,
                 decBefore.vstartup, decBefore.vupdate_offset, decBefore.vupdate_width,
                 decBefore.vready_offset, decBefore.master_en, decBefore.update_lock_held,
                 snapBefore.frame_count);
        for (uint32_t idx = 0u; idx < DCN41_TIMING_W_COUNT; ++idx) {
            RDNA4LOG("dcn-mode: W %-24s %#010x=%#010x", dcn41_timing_w_name(idx),
                     gDcn.seg[2] + dcn41_timing_w_offset(idx) + 0x80u * pipe, snapBefore.w[idx]);
        }
        for (uint32_t idx = 0u; idx < DCN41_TIMING_R_COUNT; ++idx) {
            RDNA4LOG("dcn-mode: R %-24s %#010x=%#010x", dcn41_timing_r_name(idx),
                     gDcn.seg[2] + dcn41_timing_r_offset(idx) + 0x80u * pipe, snapBefore.r[idx]);
        }

        if (arg == 0ull) {
            uint32_t firstW = 0u;
            uint32_t firstR = 0u;
            const uint32_t drift = dcn41_otg_timing_diff(&gDcn.golden, &snapBefore, &firstW, &firstR);
            if (drift != 0u && gDcn.goldenValid && gDcn.golden.otg == pipe) {
                RDNA4LOG("dcn-mode: drift=%u (w=%s r=%s); restoring baseline timing",
                         drift, dcn41_timing_w_name(firstW), dcn41_timing_r_name(firstR));
                gDcn.tag = "modegold";
                const int rc = dcn41_otg_write_timing(&gDcn.d, pipe, &gDcn.golden);
                ++gDcn.goldenRestores;
                RDNA4LOG("dcn-mode: baseline restore rc=%d", rc);
            } else {
                RDNA4LOG("dcn-mode: read-only check drift=%u", drift);
            }
            diffCount = drift;
            break;
        }

        frameStart = snapBefore.frame_count;
        struct dcn41_otg_timing programmed = snapBefore;
        uint32_t cntBefore = 0u;
        uint32_t cntDuring = 0u;
        uint32_t cntAfter = 0u;
        if (deltaMode) {
            const int adjRc = dcn41_otg_timing_adjust_v_total(&programmed, kVTotalDeltaLines);
            if (adjRc != DCN41_OK) {
                RDNA4LOG("dcn-mode: v_total delta %d rejected (%d)", kVTotalDeltaLines, adjRc);
                status = 0x50u;
                break;
            }
            mhzBefore = measure_refresh_mhz(pipe, 2000u, &cntBefore);
            RDNA4LOG("dcn-mode: pre-change %llu mHz (%u frames) vtotal %#010x->%#010x (%u->%u)",
                     static_cast<unsigned long long>(mhzBefore), cntBefore,
                     snapBefore.w[DCN41_TW_V_TOTAL], programmed.w[DCN41_TW_V_TOTAL],
                     (snapBefore.w[DCN41_TW_V_TOTAL] & 0x7FFFu) + 1u,
                     (programmed.w[DCN41_TW_V_TOTAL] & 0x7FFFu) + 1u);
        }

        gDcn.tag = deltaMode ? "modereal" : "modeset";
        const int writeRc = dcn41_otg_write_timing(&gDcn.d, pipe, &programmed);
        ++gDcn.retimings;
        RDNA4LOG("dcn-mode: wrote %s timing to OTG%u (%u regs) rc=%d dwell=%ums",
                 deltaMode ? "adjusted" : "identical", pipe, DCN41_TIMING_W_COUNT, writeRc, dwellMs);
        if (writeRc != DCN41_OK) status = 0x30u;

        wait_frames(pipe, 2u);
        if (deltaMode) {
            mhzDuring = measure_refresh_mhz(pipe, 2000u, &cntDuring);
            RDNA4LOG("dcn-mode: active %llu mHz (%u frames, base=%llu)",
                     static_cast<unsigned long long>(mhzDuring), cntDuring,
                     static_cast<unsigned long long>(mhzBefore));
        }

        if (dwellMs > 0u) {
            uint32_t prevFrame = 0u;
            (void)dcn41_otg_get_frame_count(&gDcn.d, pipe, &prevFrame);
            for (uint32_t elapsed = 0u; elapsed < dwellMs; elapsed += 250u) {
                IOSleep(250u);
                uint32_t curFrame = 0u;
                if (dcn41_otg_get_frame_count(&gDcn.d, pipe, &curFrame) != DCN41_OK) break;
                if (dcn41_frame_delta(prevFrame, curFrame) == 0u) {
                    ++stallCount;
                    ++gDcn.retimingStalls;
                    RDNA4LOG("dcn-mode: frame counter stalled at %u; restoring original timing", curFrame);
                    gDcn.tag = "modestall";
                    (void)dcn41_otg_write_timing(&gDcn.d, pipe, &snapBefore);
                    break;
                }
                prevFrame = curFrame;
            }
        }

        gDcn.tag = "moderestore";
        (void)dcn41_otg_write_timing(&gDcn.d, pipe, &snapBefore);
        wait_frames(pipe, 2u);

        if (dcn41_otg_read_timing(&gDcn.d, pipe, &snapAfter) != DCN41_OK) {
            RDNA4LOG("dcn-mode: failed to re-read OTG %u timing", pipe);
            if (status == 0u) status = 4u;
            break;
        }
        dcn41_otg_timing_decode(&snapAfter, &decAfter);
        uint32_t firstW = 0u;
        uint32_t firstR = 0u;
        diffCount = dcn41_otg_timing_diff(&snapBefore, &snapAfter, &firstW, &firstR);
        frameEnd = snapAfter.frame_count;

        RDNA4LOG("dcn-mode: verify diffs=%u(w=%s r=%s) %ux%u->%ux%u fc=%u->%u(+%u) stalls=%u allow=%llu/%llu",
                 diffCount, diffCount ? dcn41_timing_w_name(firstW) : "none",
                 diffCount ? dcn41_timing_r_name(firstR) : "none",
                 decBefore.h_active, decBefore.v_active, decAfter.h_active, decAfter.v_active,
                 frameStart, frameEnd, dcn41_frame_delta(frameStart, frameEnd), stallCount,
                 static_cast<unsigned long long>(gDcn.allow.allowed),
                 static_cast<unsigned long long>(gDcn.allow.refused));
        if (diffCount != 0u) {
            for (uint32_t idx = 0u; idx < DCN41_TIMING_W_COUNT; ++idx) {
                if (snapBefore.w[idx] != snapAfter.w[idx]) {
                    RDNA4LOG("dcn-mode: diff W %-24s %#010x->%#010x",
                             dcn41_timing_w_name(idx), snapBefore.w[idx], snapAfter.w[idx]);
                }
            }
            for (uint32_t idx = 0u; idx < DCN41_TIMING_R_COUNT; ++idx) {
                if (snapBefore.r[idx] != snapAfter.r[idx]) {
                    RDNA4LOG("dcn-mode: diff R %-24s %#010x->%#010x",
                             dcn41_timing_r_name(idx), snapBefore.r[idx], snapAfter.r[idx]);
                }
            }
            if (status == 0u) status = 0x40u;
        }
        if (deltaMode) {
            mhzAfter = measure_refresh_mhz(pipe, 2000u, &cntAfter);
            RDNA4LOG("dcn-mode: post-restore %llu mHz (%u frames; pre=%llu during=%llu)",
                     static_cast<unsigned long long>(mhzAfter), cntAfter,
                     static_cast<unsigned long long>(mhzBefore),
                     static_cast<unsigned long long>(mhzDuring));
        }
        if (dcn41_frame_delta(frameStart, frameEnd) == 0u) {
            RDNA4LOG("dcn-mode: OTG frame counter did not advance");
            if (status == 0u) status = 0x41u;
        }
    } while (false);

    if (out) {
        if (outCount > 0u) out[0] = gDcn.armed ? 1u : 0u;
        if (outCount > 1u) out[1] = status;
        if (outCount > 2u) out[2] = static_cast<uint64_t>(static_cast<int64_t>(activeOtg));
        if (outCount > 3u) out[3] = diffCount;
        if (outCount > 4u) {
            out[4] = static_cast<uint64_t>(decBefore.h_active) |
                     (static_cast<uint64_t>(decBefore.v_active) << 16) |
                     (static_cast<uint64_t>(decBefore.h_total) << 32) |
                     (static_cast<uint64_t>(decBefore.v_total) << 48);
        }
        if (outCount > 5u) {
            out[5] = static_cast<uint64_t>(decAfter.h_active) |
                     (static_cast<uint64_t>(decAfter.v_active) << 16) |
                     (static_cast<uint64_t>(decAfter.h_total) << 32) |
                     (static_cast<uint64_t>(decAfter.v_total) << 48);
        }
        if (outCount > 6u) out[6] = frameStart;
        if (outCount > 7u) out[7] = frameEnd;
        if (outCount > 8u) out[8] = dcn41_frame_delta(frameStart, frameEnd);
        if (outCount > 9u) out[9] = gDcn.allow.allowed;
        if (outCount > 10u) out[10] = gDcn.allow.refused;
        if (outCount > 11u) {
            out[11] = static_cast<uint64_t>(stallCount) |
                      (static_cast<uint64_t>(gDcn.retimings) << 16) |
                      (static_cast<uint64_t>(gDcn.goldenRestores) << 32);
        }
        if (outCount > 12u) {
            out[12] = (mhzBefore & 0xFFFFFull) |
                      ((mhzDuring & 0xFFFFFull) << 20) |
                      ((mhzAfter & 0xFFFFFull) << 40) |
                      (static_cast<uint64_t>(decBefore.update_lock_held ? 1u : 0u) << 60) |
                      (static_cast<uint64_t>(decAfter.master_en ? 1u : 0u) << 61) |
                      (static_cast<uint64_t>(deltaMode ? 1u : 0u) << 62);
        }
    }
    return status;
}

static int fm_active_pipe() {
    const uint32_t primaryPipe = garnet_primary_fb_active_otg();
    if (primaryPipe < DCN41_NUM_PIPES) return static_cast<int>(primaryPipe);
    return lit_otg();
}

uint32_t fmArmed() {
    return gDcn.armed ? 1u : 0u;
}

uint32_t fmTestFlipHeld() {
    return gDcn.flipHeld ? 1u : 0u;
}

int fmHubpGeom(uint32_t *widthOut, uint32_t *heightOut, uint32_t *pitchOut, uint32_t *fmtOut, uint32_t *swOut) {
    if (!gDcn.armed) return DCN41_E_UNINIT;
    const int pipeIdx = fm_active_pipe();
    if (pipeIdx < 0 || pipeIdx >= static_cast<int>(DCN41_NUM_PIPES)) return DCN41_E_INST;
    const uint32_t pipe = static_cast<uint32_t>(pipeIdx);
    const uint32_t dimReg = dcn_rreg(&gDcn, hubp_reg(kOffViewportDim, pipe));
    const uint32_t pitchReg = dcn_rreg(&gDcn, hubp_reg(kOffSurfPitch, pipe));
    const uint32_t cfgReg = dcn_rreg(&gDcn, hubp_reg(kOffSurfConfig, pipe));
    const uint32_t tileReg = dcn_rreg(&gDcn, hubp_reg(kOffTilingConfig, pipe));
    *widthOut = dimReg & 0xFFFFu;
    *heightOut = (dimReg >> 16) & 0xFFFFu;
    *pitchOut = (pitchReg & 0xFFFFu) + 1u;
    *fmtOut = cfgReg & 0x7Fu;
    *swOut = tileReg & 0x1Fu;
    return DCN41_OK;
}

int fmReadFront(uint32_t *pending, uint64_t *earliest) {
    if (!gDcn.armed) return DCN41_E_UNINIT;
    const int pipeIdx = fm_active_pipe();
    if (pipeIdx < 0 || pipeIdx >= static_cast<int>(DCN41_NUM_PIPES)) return DCN41_E_INST;
    bool isPending = true;
    const int rc = dcn41_hubp_is_flip_pending(&gDcn.d, static_cast<uint32_t>(pipeIdx), &isPending, earliest);
    *pending = isPending ? 1u : 0u;
    return rc;
}

int fmReadPrimary(uint64_t *mc) {
    if (!gDcn.armed) return DCN41_E_UNINIT;
    const int pipeIdx = fm_active_pipe();
    if (pipeIdx < 0 || pipeIdx >= static_cast<int>(DCN41_NUM_PIPES)) return DCN41_E_INST;
    return dcn41_hubp_read_primary_addr(&gDcn.d, static_cast<uint32_t>(pipeIdx), mc);
}

int fmFlip(uint64_t mc, const char *tag) {
    if (!gDcn.armed) return DCN41_E_UNINIT;
    rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
    if (!lease.ok) return DCN41_E_UNINIT;
    const int pipeIdx = fm_active_pipe();
    if (pipeIdx < 0 || pipeIdx >= static_cast<int>(DCN41_NUM_PIPES)) return DCN41_E_INST;
    const uint32_t pipe = static_cast<uint32_t>(pipeIdx);
    const int linearRc = dcn41_hubp_require_linear(&gDcn.d, pipe);
    if (linearRc != DCN41_OK) return linearRc;
    gDcn.tag = tag;
    return dcn41_hubp_program_flip(&gDcn.d, pipe, mc, 0u, false, false);
}

int fmSetExact(uint64_t a, uint64_t b, uint32_t n) {
    if (!gDcn.armed) return DCN41_E_UNINIT;
    const int pipeIdx = fm_active_pipe();
    if (pipeIdx < 0 || pipeIdx >= static_cast<int>(DCN41_NUM_PIPES)) return DCN41_E_INST;
    const uint32_t pipe = static_cast<uint32_t>(pipeIdx);
    if (n != 0u && !gDcn.d.hubp_request_valid[pipe]) {
        uint64_t curMc = 0ull;
        const int rc = dcn41_hubp_read_primary_addr(&gDcn.d, pipe, &curMc);
        if (rc != DCN41_OK || curMc == 0ull) return rc != DCN41_OK ? rc : DCN41_E_ADDR;
        gDcn.d.hubp_request_addr[pipe] = curMc;
        gDcn.d.hubp_request_valid[pipe] = 1;
    }
    const uint64_t targets[2] = { a, b };
    return dcn41_dev_set_flip_exact(&gDcn.d, n ? targets : nullptr, n);
}

int fmFrameCount(uint32_t *fc) {
    if (!gDcn.armed) return DCN41_E_UNINIT;
    const int pipeIdx = fm_active_pipe();
    if (pipeIdx < 0 || pipeIdx >= static_cast<int>(DCN41_NUM_PIPES)) return DCN41_E_INST;
    return dcn41_otg_get_frame_count(&gDcn.d, static_cast<uint32_t>(pipeIdx), fc);
}

uint64_t fmAllowCounts(uint64_t *refused) {
    if (refused) *refused = gDcn.allow.refused;
    return gDcn.allow.allowed;
}

int fmCrcBegin() {
    if (!gDcn.armed) return DCN41_E_UNINIT;
    rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
    if (!lease.ok) return DCN41_E_UNINIT;
    const int pipeIdx = fm_active_pipe();
    if (pipeIdx < 0 || pipeIdx >= static_cast<int>(DCN41_NUM_PIPES)) return DCN41_E_INST;
    const uint32_t pipe = static_cast<uint32_t>(pipeIdx);
    bool otgOn = false;
    uint32_t actW = 0u;
    uint32_t actH = 0u;
    if (dcn41_otg_get_active_size(&gDcn.d, pipe, &otgOn, &actW, &actH) != DCN41_OK ||
        !otgOn || actW == 0u || actH == 0u) {
        return DCN41_E_INST;
    }
    crc_enable(pipe, actW, actH);
    wait_frames(pipe, 3u);
    return DCN41_OK;
}

int fmCrcRead(uint32_t frames, uint32_t *rg, uint32_t *b) {
    if (!gDcn.armed) return DCN41_E_UNINIT;
    const int pipeIdx = fm_active_pipe();
    if (pipeIdx < 0 || pipeIdx >= static_cast<int>(DCN41_NUM_PIPES)) return DCN41_E_INST;
    const uint32_t pipe = static_cast<uint32_t>(pipeIdx);
    if (frames > 0u) wait_frames(pipe, frames);
    crc_read(pipe, rg, b);
    return DCN41_OK;
}

void fmCrcEnd() {
    if (!gDcn.armed) return;
    rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
    if (!lease.ok) return;
    const int pipeIdx = fm_active_pipe();
    if (pipeIdx < 0 || pipeIdx >= static_cast<int>(DCN41_NUM_PIPES)) return;
    crc_disable(static_cast<uint32_t>(pipeIdx));
}

} // namespace rdna4dcn
