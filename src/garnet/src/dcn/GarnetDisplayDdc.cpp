// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// GarnetDisplayDdc.cpp: Zero-fbLock GarnetI2CInterface, GarnetDisplayParameterHandler,
// coalesced thread_call worker, Dekker S3/HPD/unload quiesce barrier, and lifecycle facade.

#include "GarnetDisplayDdc.hpp"
#include "dcn41_i2c_aux_xfer.hpp"
#include "../amd/rdna4_log.h"
#if GARNET_BOOTKC_LATEBIND
#include "../syskc_latebind.hpp"
#endif

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>

#define DDCLOG(fmt, ...) ::amdgpu::rdna4_logf("ddc: " fmt "\n", ##__VA_ARGS__)

namespace {

uint64_t ddc_now_ms() {
    uint64_t up = 0u;
    uint64_t ns = 0u;
    clock_get_uptime(&up);
    absolutetime_to_nanoseconds(up, &ns);
    return ns / 1000000ULL;
}

rdna4ddc::BootPolicy read_boot_policy() {
    uint32_t i2cVal = 1u;
    uint32_t ddcVal = 1u;
    uint32_t edmVal = 0u;
    const bool hasI2c = PE_parse_boot_argn("garnet-i2c", &i2cVal, sizeof(i2cVal));
    const bool hasDdc = PE_parse_boot_argn("garnet-ddc", &ddcVal, sizeof(ddcVal));
    const bool hasEdm = PE_parse_boot_argn("garnet-ddc-edm", &edmVal, sizeof(edmVal));
    rdna4ddc::BootPolicy pol = rdna4ddc::compute_boot_policy(hasI2c, i2cVal, hasDdc, ddcVal, hasEdm, edmVal);
#if GARNET_BOOTKC_LATEBIND
    pol.ddcParamHandlerEnabled = false;
#endif
    return pol;
}

IOReturn xfer_status_to_ioreturn(rdna4ddc::XferStatus st) {
    switch (st) {
        case rdna4ddc::XferStatus::kOk:            return kIOReturnSuccess;
        case rdna4ddc::XferStatus::kBadArg:        return kIOReturnBadArgument;
        case rdna4ddc::XferStatus::kUnsupported:   return kIOReturnUnsupportedMode;
        case rdna4ddc::XferStatus::kDenied:        return kIOReturnNotPrivileged;
        case rdna4ddc::XferStatus::kNotReady:      return kIOReturnNotReady;
        case rdna4ddc::XferStatus::kDisconnected:  return kIOReturnNoDevice;
        case rdna4ddc::XferStatus::kBusy:          return kIOReturnBusy;
        case rdna4ddc::XferStatus::kPreempted:     return kIOReturnAborted;
        case rdna4ddc::XferStatus::kNack:          return kIOReturnNoDevice;
        case rdna4ddc::XferStatus::kTimeout:       return kIOReturnTimeout;
        case rdna4ddc::XferStatus::kAborted:       return kIOReturnAborted;
        case rdna4ddc::XferStatus::kOverflow:      return kIOReturnOverrun;
        case rdna4ddc::XferStatus::kWriteRefused:  return kIOReturnNotPermitted;
        case rdna4ddc::XferStatus::kBreakerOpen:   return kIOReturnNotResponding;
        case rdna4ddc::XferStatus::kVcpUnsupported:return kIOReturnUnsupported;
        case rdna4ddc::XferStatus::kBadChecksum:
        case rdna4ddc::XferStatus::kIoError:
        default:                                   return kIOReturnIOError;
    }
}

struct HeadSlot {
    IOLock *lock = nullptr;
    IOLock *ioLock = nullptr;
    rdna4ddc::QuiesceState quiesce {};
    rdna4ddc::DisplayDdcState ddc {};
    rdna4ddc::DdcCiPacing pacing {};
    rdna4dcn::DdcBusTarget bus {};
    rdna4ddc::BootPolicy policy {};
    uint64_t interfaceId = 0u;
    uint32_t paramsSignature = 0u;
    bool attached = false;
    bool paramsPublished = false;
    bool probePending = false;
    bool workerActive = false;
    bool dpmsBlanked = false;

    IOService *fb = nullptr;
    IOService *i2cIface = nullptr;
#if !GARNET_BOOTKC_LATEBIND
    IODisplay *display = nullptr;
    GarnetDisplayParameterHandler *paramHandler = nullptr;
#endif
    thread_call_t workerCall = nullptr;
};

HeadSlot gHeads[rdna4ddc::kMaxHeads] {};

IOLock *ensure_head_lock(HeadSlot &h) {
    IOLock *lk = __atomic_load_n(&h.lock, __ATOMIC_ACQUIRE);
    if (lk) return lk;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&h.lock, &expected, fresh, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return expected;
}

IOLock *ensure_io_lock(HeadSlot &h) {
    IOLock *lk = __atomic_load_n(&h.ioLock, __ATOMIC_ACQUIRE);
    if (lk) return lk;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&h.ioLock, &expected, fresh, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return expected;
}

uint32_t verified_params_signature(const rdna4ddc::DisplayDdcState &ddc) {
    uint32_t sig = 2166136261u;
    for (uint32_t i = 0u; i < rdna4ddc::kParamCount; ++i) {
        const rdna4ddc::VcpChannelState &ch = ddc.ch[i];
        sig = (sig ^ static_cast<uint32_t>(ch.supported)) * 16777619u;
        if (!ch.supported) continue;
        sig = (sig ^ static_cast<uint32_t>(ch.maxValue)) * 16777619u;
        sig = (sig ^ static_cast<uint32_t>(ch.cachedValue)) * 16777619u;
    }
    return sig;
}

// Caller holds ioLock. The pacing deadline is updated under lock after each DDC write.
bool wait_for_ddc_slot(HeadSlot &h) {
    for (;;) {
        uint64_t deadline = 0u;
        IOLockLock(h.lock);
        deadline = h.pacing.nextDdcAllowedMs;
        IOLockUnlock(h.lock);

        const uint64_t now = ddc_now_ms();
        if (now >= deadline) return true;
        if (h.quiesce.is_stopping()) return false;
        const uint64_t remaining = deadline - now;
        IOSleep(static_cast<uint32_t>(remaining > 10u ? 10u : remaining));
    }
}

void schedule_head_worker(HeadSlot &h, uint32_t delayMs) {
    if (!h.quiesce.enter_io()) return;
    thread_call_t call = __atomic_load_n(&h.workerCall, __ATOMIC_ACQUIRE);
    if (call) {
        if (delayMs == 0u) {
            (void)thread_call_enter(call);
        } else {
            uint64_t deadline = 0u;
            clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
            (void)thread_call_enter_delayed(call, deadline);
        }
    }
    h.quiesce.leave_io();
}

// Dekker quiesce barrier: mark stopping, drain active callers/workers, cancel queued
// thread_call, and drain any callback that started concurrently before cancel.
void quiesce_head(HeadSlot &h) {
    (void)h.quiesce.begin_quiesce();
    thread_call_t call = __atomic_load_n(&h.workerCall, __ATOMIC_ACQUIRE);
    if (call) {
        (void)thread_call_cancel(call);
    }
    while (!h.quiesce.is_quiesced()) {
        IOSleep(1u);
    }
    if (call) {
        (void)thread_call_cancel(call);
        while (!h.quiesce.is_quiesced()) {
            IOSleep(1u);
        }
    }
}

#if !GARNET_BOOTKC_LATEBIND
const OSSymbol *param_id_to_symbol(rdna4ddc::ParamId p) {
    switch (p) {
        case rdna4ddc::kParamBrightness:    return gIODisplayBrightnessKey;
        case rdna4ddc::kParamContrast:      return gIODisplayContrastKey;
        case rdna4ddc::kParamSpeakerVolume: return gIODisplaySpeakerVolumeKey;
        case rdna4ddc::kParamAudioMute:     return gIODisplayAudioMuteAndScreenBlankKey;
        default:                            return nullptr;
    }
}

// Build a fresh IODisplayParameters dictionary containing ONLY hardware-verified VCPs.
// Non-DDC monitors/TVs/KVMs produce nullptr so no fake sliders are exposed.
OSDictionary *build_verified_params_locked(const HeadSlot &h) {
    if (!h.ddc.has_any_verified_param()) return nullptr;
    OSDictionary *dict = OSDictionary::withCapacity(8u);
    if (!dict) return nullptr;

    bool anyAdded = false;
    for (uint32_t i = 0u; i < rdna4ddc::kParamCount; ++i) {
        const auto p = static_cast<rdna4ddc::ParamId>(i);
        const rdna4ddc::VcpChannelState &ch = h.ddc.ch[i];
        if (!ch.supported) continue;
        const OSSymbol *sym = param_id_to_symbol(p);
        if (!sym) continue;
        const SInt32 minVal = (p == rdna4ddc::kParamAudioMute) ? rdna4ddc::kAudioMuteOn : 0;
        const SInt32 maxVal = static_cast<SInt32>(ch.maxValue);
        if (IODisplay::addParameter(dict, sym, minVal, maxVal)) {
            (void)IODisplay::setParameter(dict, sym, static_cast<SInt32>(ch.cachedValue));
            anyAdded = true;
        }
    }

    if (!anyAdded) {
        dict->release();
        return nullptr;
    }

    if (gIODisplayParametersCommitKey) {
        if (IODisplay::addParameter(dict, gIODisplayParametersCommitKey, 0, 1)) {
            (void)IODisplay::setParameter(dict, gIODisplayParametersCommitKey, 0);
        }
    }
    return dict;
}
#endif

void publish_params_to_display(HeadSlot &h) {
#if !GARNET_BOOTKC_LATEBIND
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    IODisplay *disp = nullptr;
    OSDictionary *fresh = nullptr;
    bool tagEdm = false;

    IOLockLock(lk);
    if (h.display && h.policy.ddcParamHandlerEnabled) {
        const uint32_t sig = verified_params_signature(h.ddc);
        if (h.paramsPublished && sig == h.paramsSignature) {
            IOLockUnlock(lk);
            return;
        }
        fresh = build_verified_params_locked(h);
        if (fresh) {
            disp = h.display;
            disp->retain();
            h.paramsPublished = true;
            h.paramsSignature = sig;
            tagEdm = h.policy.edmCapabilityTag;
        } else {
            h.paramsPublished = false;
            h.paramsSignature = 0u;
        }
    }
    IOLockUnlock(lk);

    if (disp && fresh) {
        if (gIODisplayParametersKey) {
            disp->setProperty(gIODisplayParametersKey, fresh);
        }
        if (tagEdm && gIODisplayCapabilityStringKey) {
            if (OSString *edmStr = OSString::withCString("model(EDM)")) {
                disp->setProperty(gIODisplayCapabilityStringKey, edmStr);
                edmStr->release();
            }
        }
    }
    if (fresh) fresh->release();
    if (disp) disp->release();
#else
    (void)h;
#endif
}

void sync_cached_param_to_display(HeadSlot &h, rdna4ddc::ParamId p, uint16_t val) {
#if !GARNET_BOOTKC_LATEBIND
    const OSSymbol *sym = param_id_to_symbol(p);
    if (!sym) return;
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    IODisplay *disp = nullptr;
    OSDictionary *fresh = nullptr;
    IOLockLock(lk);
    const uint32_t sig = verified_params_signature(h.ddc);
    if (h.display && (!h.paramsPublished || sig != h.paramsSignature)) {
        fresh = build_verified_params_locked(h);
    }
    if (fresh) {
        (void)IODisplay::setParameter(fresh, sym, static_cast<SInt32>(val));
        disp = h.display;
        disp->retain();
        h.paramsPublished = true;
        h.paramsSignature = sig;
    }
    IOLockUnlock(lk);

    if (disp && fresh && gIODisplayParametersKey) {
        disp->setProperty(gIODisplayParametersKey, fresh);
    }
    if (fresh) fresh->release();
    if (disp) disp->release();
#else
    (void)h;
    (void)p;
    (void)val;
#endif
}

bool run_hardware_probe(uint32_t headIndex, HeadSlot &h) {
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return false;

    IOLockLock(lk);
    const rdna4dcn::DdcBusTarget bus = h.bus;
    const bool breakerAllows = h.ddc.breaker.allows_io(ddc_now_ms());
    IOLockUnlock(lk);

    if (!breakerAllows || h.quiesce.is_stopping()) return false;

    struct ProbeSpec {
        rdna4ddc::ParamId param;
        uint8_t vcp;
    };
    static constexpr ProbeSpec kContinuous[3] = {
        { rdna4ddc::kParamBrightness,    rdna4ddc::kVcpBrightness },
        { rdna4ddc::kParamContrast,      rdna4ddc::kVcpContrast },
        { rdna4ddc::kParamSpeakerVolume, rdna4ddc::kVcpSpeakerVolume },
    };

    for (uint32_t i = 0u; i < 3u; ++i) {
        if (h.quiesce.is_stopping()) return false;
        rdna4ddc::VcpReply reply {};
        rdna4ddc::XferStatus st = rdna4dcn::ddc_get_vcp(bus, kContinuous[i].vcp, &reply);
        if (st == rdna4ddc::XferStatus::kBadChecksum && !h.quiesce.is_stopping()) {
            IOSleep(rdna4ddc::kSetVcpSettleMs);
            st = rdna4dcn::ddc_get_vcp(bus, kContinuous[i].vcp, &reply);
        }
        const uint64_t nowMs = ddc_now_ms();
        IOLockLock(lk);
        if (st == rdna4ddc::XferStatus::kOk) {
            (void)h.ddc.apply_continuous_probe(kContinuous[i].param, reply, nowMs);
        } else if (st == rdna4ddc::XferStatus::kNack || st == rdna4ddc::XferStatus::kTimeout ||
                   st == rdna4ddc::XferStatus::kAborted) {
            h.ddc.breaker.record_failure(nowMs);
        }
        const bool stopNow = !h.ddc.breaker.allows_io(nowMs);
        IOLockUnlock(lk);
        if (stopNow) break;
    }

    if (!h.quiesce.is_stopping()) {
        rdna4ddc::VcpReply reply8D {};
        const rdna4ddc::XferStatus st8D = rdna4dcn::ddc_get_vcp(bus, rdna4ddc::kVcpAudioMute, &reply8D);
        const uint64_t nowMs = ddc_now_ms();
        IOLockLock(lk);
        if (st8D == rdna4ddc::XferStatus::kOk) {
            (void)h.ddc.apply_mute_probe(reply8D, nowMs);
        } else {
            // Unsupported or missing VCP 0x8D falls back to VCP 0x62 = 0 only if 0x62 verified.
            rdna4ddc::VcpReply empty {};
            (void)h.ddc.apply_mute_probe(empty, nowMs);
        }
        h.ddc.probeCompleted = true;
        const bool verified = h.ddc.has_any_verified_param();
        const bool br = h.ddc.ch[rdna4ddc::kParamBrightness].supported;
        const bool ct = h.ddc.ch[rdna4ddc::kParamContrast].supported;
        const bool sv = h.ddc.ch[rdna4ddc::kParamSpeakerVolume].supported;
        const bool mt = h.ddc.ch[rdna4ddc::kParamAudioMute].supported;
        const bool fb62 = h.ddc.muteFallbackToVol62;
        IOLockUnlock(lk);

        if (verified) {
            DDCLOG("head %u probe verified: brightness=%u contrast=%u volume=%u mute=%u(fb62=%u)",
                   headIndex, br ? 1u : 0u, ct ? 1u : 0u, sv ? 1u : 0u, mt ? 1u : 0u, fb62 ? 1u : 0u);
        } else {
            DDCLOG("head %u probe: no verified DDC/CI VCPs (fail-closed, zero params published)", headIndex);
        }
        return verified;
    }
    return false;
}

void ddc_worker_trampoline(thread_call_param_t p0, thread_call_param_t) {
    const uint32_t headIndex = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p0));
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    if (!h.quiesce.enter_io()) return;

    IOLock *lk = ensure_head_lock(h);
    if (!lk) {
        h.quiesce.leave_io();
        return;
    }

    // Serialize worker execution per head.
    IOLockLock(lk);
    if (h.workerActive) {
        IOLockUnlock(lk);
        h.quiesce.leave_io();
        return;
    }
    h.workerActive = true;
    IOLockUnlock(lk);

    for (;;) {
        bool doProbe = false;
        rdna4ddc::PendingWrite pw {};
        bool haveWrite = false;
        bool doSave = false;
        uint32_t rearmCommitMs = 0u;
        rdna4dcn::DdcBusTarget bus {};

        const uint64_t nowMs = ddc_now_ms();
        IOLockLock(lk);
        if (h.quiesce.is_stopping()) {
            h.workerActive = false;
            IOLockUnlock(lk);
            break;
        }
        bus = h.bus;
        if (h.probePending) {
            h.probePending = false;
            doProbe = true;
        } else if (h.ddc.pop_next_pending_write(nowMs, &pw)) {
            haveWrite = true;
        } else if (h.ddc.should_send_save_now(nowMs)) {
            h.ddc.mark_save_sent(nowMs);
            doSave = true;
        } else {
            if (h.ddc.commitPending && h.ddc.breaker.allows_io(nowMs)) {
                const uint64_t targetMs = h.ddc.lastCommitRequestMs + rdna4ddc::kSaveDebounceMs;
                if (targetMs > nowMs) {
                    rearmCommitMs = static_cast<uint32_t>(targetMs - nowMs);
                }
            }
            // Clear workerActive atomically with the empty-queue check to prevent lost wakeups.
            h.workerActive = false;
            IOLockUnlock(lk);
            if (rearmCommitMs > 0u && !h.quiesce.is_stopping()) {
                schedule_head_worker(h, rearmCommitMs);
            }
            break;
        }
        IOLockUnlock(lk);

        if (doProbe) {
            IOLock *io = ensure_io_lock(h);
            if (!io) {
                IOLockLock(lk);
                h.workerActive = false;
                IOLockUnlock(lk);
                break;
            }
            IOLockLock(io);
            const bool ready = wait_for_ddc_slot(h) && !h.quiesce.is_stopping();
            const bool verified = ready && run_hardware_probe(headIndex, h);
            IOLockUnlock(io);
            if (verified) publish_params_to_display(h);
            if (!ready) break;
            continue;
        }

        if (haveWrite) {
            IOLock *io = ensure_io_lock(h);
            if (!io) {
                IOLockLock(lk);
                h.workerActive = false;
                IOLockUnlock(lk);
                break;
            }
            IOLockLock(io);
            const bool ready = wait_for_ddc_slot(h) && !h.quiesce.is_stopping();
            if (ready) {
                const rdna4ddc::XferStatus st =
                    rdna4dcn::ddc_set_vcp(bus, pw.vcp, pw.wireValue);
                const uint64_t doneMs = ddc_now_ms();
                IOLockLock(lk);
                h.ddc.complete_write(pw, st, doneMs);
                h.pacing.after_set_vcp(doneMs);
                IOLockUnlock(lk);
            }
            IOLockUnlock(io);
            if (!ready) break;
            continue;
        }

        if (doSave) {
            IOLock *io = ensure_io_lock(h);
            if (!io) {
                IOLockLock(lk);
                h.workerActive = false;
                IOLockUnlock(lk);
                break;
            }
            IOLockLock(io);
            const bool ready = wait_for_ddc_slot(h) && !h.quiesce.is_stopping();
            if (ready) {
                (void)rdna4dcn::ddc_save_settings(bus);
                const uint64_t doneMs = ddc_now_ms();
                IOLockLock(lk);
                h.pacing.after_save(doneMs);
                IOLockUnlock(lk);
            }
            IOLockUnlock(io);
            if (!ready) break;
            continue;
        }
    }

    IOLockLock(lk);
    h.workerActive = false;
    IOLockUnlock(lk);
    h.quiesce.leave_io();
}

IOReturn execute_i2c_request_for_head(uint32_t headIndex, IOI2CRequest *request, bool fromUserspace) {
    if (!request || headIndex >= rdna4ddc::kMaxHeads) return kIOReturnBadArgument;
    HeadSlot &h = gHeads[headIndex];
    if (!h.policy.i2cEnabled) {
        request->result = kIOReturnUnsupportedMode;
        return kIOReturnUnsupportedMode;
    }
    if (!h.quiesce.enter_io()) {
        request->result = kIOReturnNotReady;
        return kIOReturnNotReady;
    }

    IOLock *lk = ensure_head_lock(h);
    if (!lk) {
        h.quiesce.leave_io();
        request->result = kIOReturnNoMemory;
        return kIOReturnNoMemory;
    }

    const uint8_t sendAddr7 = rdna4ddc::normalize_i2c_addr7(request->sendAddress);
    const uint8_t replyAddr7 = rdna4ddc::normalize_i2c_addr7(request->replyAddress);
    const bool targetsDdcCi = (request->sendTransactionType != kIOI2CNoTransactionType &&
                               sendAddr7 == rdna4ddc::kDdcAddr7) ||
                              (request->replyTransactionType != kIOI2CNoTransactionType &&
                               replyAddr7 == rdna4ddc::kDdcAddr7);

    IOLock *io = nullptr;
    if (targetsDdcCi) {
        io = ensure_io_lock(h);
        if (!io) {
            h.quiesce.leave_io();
            request->result = kIOReturnNoMemory;
            return kIOReturnNoMemory;
        }
        IOLockLock(io);
    }

    const uint64_t nowMs = ddc_now_ms();
    IOLockLock(lk);
    const bool attached = h.attached;
    const rdna4dcn::DdcBusTarget bus = h.bus;
    const bool breakerBlocked = targetsDdcCi && !h.ddc.breaker.allows_io(nowMs);
    IOLockUnlock(lk);

    if (!attached) {
        if (io) IOLockUnlock(io);
        h.quiesce.leave_io();
        request->result = kIOReturnNotReady;
        return kIOReturnNotReady;
    }
    if (breakerBlocked) {
        request->result = kIOReturnNotResponding;
        request->sendBytes = 0u;
        request->replyBytes = 0u;
        if (io) IOLockUnlock(io);
        h.quiesce.leave_io();
        if (request->completion) request->completion(request);
        return kIOReturnSuccess;
    }

    uint64_t delayNs = 0u;
    if (request->minReplyDelay != 0u) {
        absolutetime_to_nanoseconds(request->minReplyDelay, &delayNs);
    }
    uint32_t delayMs = static_cast<uint32_t>(delayNs / 1000000ULL);
    if (delayNs > 0u && delayMs == 0u) delayMs = 1u;

    rdna4ddc::TransportReq xreq {};
    xreq.sendType = request->sendTransactionType;
    xreq.replyType = request->replyTransactionType;
    xreq.commFlags = request->commFlags;
    xreq.sendAddress = request->sendAddress;
    xreq.replyAddress = request->replyAddress;
    xreq.sendSubAddress = request->sendSubAddress;
    xreq.replySubAddress = request->replySubAddress;
    xreq.minReplyDelayMs = rdna4ddc::clamp_reply_delay_ms(delayMs);
    xreq.sendBuf = reinterpret_cast<const uint8_t *>(request->sendBuffer);
    xreq.sendBytes = request->sendBytes;
    xreq.replyBuf = reinterpret_cast<uint8_t *>(request->replyBuffer);
    xreq.replyBytes = request->replyBytes;
    xreq.fromUserspace = fromUserspace;

    if (io && !wait_for_ddc_slot(h)) {
        request->result = kIOReturnNotReady;
        request->sendBytes = 0u;
        request->replyBytes = 0u;
        IOLockUnlock(io);
        h.quiesce.leave_io();
        if (request->completion) request->completion(request);
        return kIOReturnNotReady;
    }

    uint8_t ddcCommand = 0u;
    const bool haveDdcCommand =
        rdna4ddc::decode_ddc_ci_command(xreq.sendBuf, xreq.sendBytes, &ddcCommand);
    const rdna4ddc::TransportResult xres = rdna4dcn::ddc_execute_xfer(bus, xreq);
    request->sendBytes = xres.sendBytesDone;
    request->replyBytes = xres.replyBytesDone;
    request->result = xfer_status_to_ioreturn(xres.status);

    const uint64_t doneMs = ddc_now_ms();
    if (targetsDdcCi) {
        rdna4ddc::ParamId syncedParam = rdna4ddc::kParamCount;
        uint16_t syncedVal = 0u;
        bool needSync = false;

        IOLockLock(lk);
        if (xres.status == rdna4ddc::XferStatus::kOk) {
            h.ddc.breaker.record_success();
            if (xreq.sendType != rdna4ddc::kTxnNone && sendAddr7 == rdna4ddc::kDdcAddr7) {
                uint8_t vcp = 0u;
                uint16_t val = 0u;
                if (rdna4ddc::decode_set_vcp_snoop(xreq.sendBuf, xreq.sendBytes, &vcp, &val)) {
                    if (h.ddc.apply_external_set_vcp(vcp, val, doneMs, &syncedParam)) {
                        syncedVal = h.ddc.ch[syncedParam].cachedValue;
                        needSync = true;
                    }
                }
            }
        } else if (xres.status == rdna4ddc::XferStatus::kNack ||
                   xres.status == rdna4ddc::XferStatus::kTimeout ||
                   xres.status == rdna4ddc::XferStatus::kAborted) {
            h.ddc.breaker.record_failure(doneMs);
        }
        if (haveDdcCommand && ddcCommand == rdna4ddc::kCmdSetVcp) {
            h.pacing.after_set_vcp(doneMs);
        } else if (haveDdcCommand && ddcCommand == rdna4ddc::kCmdSaveSettings) {
            h.pacing.after_save(doneMs);
        }
        IOLockUnlock(lk);
        IOLockUnlock(io);

        if (needSync) {
            sync_cached_param_to_display(h, syncedParam, syncedVal);
        }
    }

    h.quiesce.leave_io();
    if (request->completion) {
        request->completion(request);
    }
    return kIOReturnSuccess;
}

}  // namespace

#if !GARNET_BOOTKC_LATEBIND
// ---- GarnetI2CInterface ------------------------------------------------------------------------

OSDefineMetaClassAndStructors(GarnetI2CInterface, IOI2CInterface)

GarnetI2CInterface *GarnetI2CInterface::withHead(uint32_t headIndex, uint64_t interfaceId, bool isDp) {
    if (headIndex >= rdna4ddc::kMaxHeads) return nullptr;
    auto *obj = new GarnetI2CInterface;
    if (!obj) return nullptr;
    if (!obj->init()) {
        obj->release();
        return nullptr;
    }
    obj->fHeadIndex = headIndex;
    obj->fIsDp = isDp;
    obj->fID = interfaceId;
    obj->setProperty(kIOI2CBusTypeKey,
                     static_cast<unsigned long long>(isDp ? kIOI2CBusTypeDisplayPort : kIOI2CBusTypeI2C),
                     32u);
    obj->setProperty(kIOI2CTransactionTypesKey,
                     static_cast<unsigned long long>(isDp ? 0x1Fu : 0x0Fu), 32u);
    obj->setProperty(kIOI2CSupportedCommFlagsKey,
                     static_cast<unsigned long long>(kIOI2CUseSubAddressCommFlag), 32u);
    return obj;
}

IOReturn GarnetI2CInterface::startIO(IOI2CRequest *request) {
    return execute_i2c_request_for_head(fHeadIndex, request, /*fromUserspace=*/true);
}

void GarnetI2CInterface::stop(IOService *provider) {
    if (fHeadIndex < rdna4ddc::kMaxHeads) {
        quiesce_head(gHeads[fHeadIndex]);
    }
    IOI2CInterface::stop(provider);
}

// ---- GarnetDisplayParameterHandler -------------------------------------------------------------

OSDefineMetaClassAndStructors(GarnetDisplayParameterHandler, IODisplayParameterHandler)

GarnetDisplayParameterHandler *GarnetDisplayParameterHandler::withHead(uint32_t headIndex) {
    if (headIndex >= rdna4ddc::kMaxHeads) return nullptr;
    auto *obj = new GarnetDisplayParameterHandler;
    if (!obj) return nullptr;
    if (!obj->init()) {
        obj->release();
        return nullptr;
    }
    obj->fHeadIndex = headIndex;
    return obj;
}

bool GarnetDisplayParameterHandler::setDisplay(IODisplay *display) {
    if (!display || fHeadIndex >= rdna4ddc::kMaxHeads) return false;
    HeadSlot &h = gHeads[fHeadIndex];
    if (!h.policy.ddcParamHandlerEnabled) return false;

    IOLock *lk = ensure_head_lock(h);
    if (!lk) return false;

    bool haveVerified = false;
    IOLockLock(lk);
    if (h.display != display) {
        if (h.display) h.display->release();
        h.display = display;
        h.display->retain();
        h.paramsPublished = false;
    }
    haveVerified = h.ddc.has_any_verified_param();
    if (!haveVerified) {
        h.probePending = true;
    }
    IOLockUnlock(lk);

    if (haveVerified) {
        publish_params_to_display(h);
    } else {
        schedule_head_worker(h, 0u);
    }
    return true;
}

bool GarnetDisplayParameterHandler::doIntegerSet(OSDictionary *params, const OSSymbol *paramName,
                                                 UInt32 value) {
    if (!paramName || fHeadIndex >= rdna4ddc::kMaxHeads) return false;
    HeadSlot &h = gHeads[fHeadIndex];
    if (!h.policy.ddcParamHandlerEnabled || h.quiesce.is_stopping()) return false;

    IOLock *lk = ensure_head_lock(h);
    if (!lk) return false;

    const uint64_t nowMs = ddc_now_ms();
    if (paramName == gIODisplayParametersCommitKey) {
        IOLockLock(lk);
        const bool ok = h.ddc.request_commit(nowMs);
        IOLockUnlock(lk);
        if (ok) {
            schedule_head_worker(h, rdna4ddc::kSaveDebounceMs);
        }
        return ok;
    }

    rdna4ddc::ParamId pid = rdna4ddc::kParamCount;
    if (paramName == gIODisplayBrightnessKey) pid = rdna4ddc::kParamBrightness;
    else if (paramName == gIODisplayContrastKey) pid = rdna4ddc::kParamContrast;
    else if (paramName == gIODisplaySpeakerVolumeKey) pid = rdna4ddc::kParamSpeakerVolume;
    else if (paramName == gIODisplayAudioMuteAndScreenBlankKey) pid = rdna4ddc::kParamAudioMute;
    else return false;

    uint16_t clamped = 0u;
    IOLockLock(lk);
    const bool accepted = h.ddc.request_set_param(pid, value, nowMs, &clamped);
    IOLockUnlock(lk);

    if (!accepted) return false;
    if (params) {
        (void)IODisplay::setParameter(params, paramName, static_cast<SInt32>(clamped));
    }
    schedule_head_worker(h, 0u);
    return true;
}

bool GarnetDisplayParameterHandler::doDataSet(const OSSymbol *, OSData *) {
    return false;
}

bool GarnetDisplayParameterHandler::doUpdate(void) {
    if (fHeadIndex >= rdna4ddc::kMaxHeads) return false;
    HeadSlot &h = gHeads[fHeadIndex];
    if (!h.policy.ddcParamHandlerEnabled || h.quiesce.is_stopping()) return false;

    IOLock *lk = ensure_head_lock(h);
    if (!lk) return false;

    const uint64_t nowMs = ddc_now_ms();
    bool needRefresh = false;
    IOLockLock(lk);
    for (uint32_t i = 0u; i < rdna4ddc::kParamCount; ++i) {
        if (h.ddc.should_refresh_read_cache(static_cast<rdna4ddc::ParamId>(i), nowMs)) {
            needRefresh = true;
            break;
        }
    }
    if (needRefresh) {
        h.probePending = true;
    }
    IOLockUnlock(lk);

    if (needRefresh) {
        schedule_head_worker(h, 0u);
    }
    return true;
}

void GarnetDisplayParameterHandler::stop(IOService *provider) {
    if (fHeadIndex < rdna4ddc::kMaxHeads) {
        HeadSlot &h = gHeads[fHeadIndex];
        quiesce_head(h);
        if (IOLock *lk = ensure_head_lock(h)) {
            IOLockLock(lk);
            if (h.display) { h.display->release(); h.display = nullptr; }
            h.paramsPublished = false;
            IOLockUnlock(lk);
        }
    }
    IODisplayParameterHandler::stop(provider);
}
#endif  // !GARNET_BOOTKC_LATEBIND

IOReturn garnet_ddc_late_i2c_start_io(uint32_t headIndex, IOI2CRequest *request) {
    return execute_i2c_request_for_head(headIndex, request, /*fromUserspace=*/true);
}

void garnet_ddc_late_i2c_stop(uint32_t headIndex) {
    if (headIndex < rdna4ddc::kMaxHeads) {
        quiesce_head(gHeads[headIndex]);
    }
}

// ---- Lifecycle Facade --------------------------------------------------------------------------

bool garnet_ddc_attach_display(IOService *fb, const GarnetDdcHeadConfig &cfg) {
    if (!fb || cfg.headIndex >= rdna4ddc::kMaxHeads) return false;

    rdna4dcn::ddc_transport_init();
    const rdna4ddc::BootPolicy policy = read_boot_policy();
    if (!policy.i2cEnabled) {
        DDCLOG("head %u disabled by boot-arg garnet-i2c=0", cfg.headIndex);
        return false;
    }

    garnet_ddc_detach_display(cfg.headIndex);

    HeadSlot &h = gHeads[cfg.headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return false;

    uint64_t ifaceId = cfg.interfaceId;
    if (ifaceId == 0u) {
        const uint64_t regId = fb->getRegistryEntryID();
        ifaceId = (regId != 0u) ? ((regId << 4) | (cfg.headIndex & 0xFu))
                                : (0x47524E5400000001ULL + cfg.headIndex);
    }

    thread_call_t call = thread_call_allocate(
        &ddc_worker_trampoline,
        reinterpret_cast<thread_call_param_t>(static_cast<uintptr_t>(cfg.headIndex)));
    if (!call) return false;

    IOLockLock(lk);
    h.bus.isDp = cfg.isDp;
    h.bus.ddcLine = cfg.ddcLine;
    h.bus.auxInst = cfg.auxInst;
    h.bus.hpdInst = cfg.hpdInst;
    h.bus.mstActive = cfg.mstActive;
    h.policy = policy;
    h.interfaceId = ifaceId;
    h.ddc.reset_for_disconnect();
    h.pacing = {};
    h.ddc.set_hdr10_active(cfg.hdr10Active);
    h.paramsPublished = false;
    h.dpmsBlanked = false;
    h.probePending = policy.ddcParamHandlerEnabled;
    h.fb = fb;
    h.fb->retain();
    __atomic_store_n(&h.workerCall, call, __ATOMIC_RELEASE);
    h.attached = true;
    IOLockUnlock(lk);
    h.quiesce.rearm();

    // Attach zero-fbLock GarnetI2CInterface and publish IOFBI2CInterfaceIDs (omitting IOFBI2CInterfaceInfo).
#if GARNET_BOOTKC_LATEBIND
    IOService *i2c = garnet_latebind::create_late_i2c_interface(cfg.headIndex, ifaceId, cfg.isDp);
    if (i2c) {
        if (i2c->attach(fb)) {
            (void)garnet_latebind::register_late_i2c_interface(i2c, ifaceId);
            if (OSArray *ids = OSArray::withCapacity(1u)) {
                if (OSNumber *num = OSNumber::withNumber(ifaceId, 64u)) {
                    ids->setObject(num);
                    num->release();
                    fb->setProperty(kIOFBI2CInterfaceIDsKey, ids);
                }
                ids->release();
            }
            IOLockLock(lk);
            h.i2cIface = i2c;
            IOLockUnlock(lk);
        } else {
            i2c->release();
        }
    }
#else
    GarnetI2CInterface *i2c = GarnetI2CInterface::withHead(cfg.headIndex, ifaceId, cfg.isDp);
    if (i2c) {
        if (i2c->attach(fb)) {
            (void)i2c->registerI2C(ifaceId);
            if (OSArray *ids = OSArray::withCapacity(1u)) {
                if (OSNumber *num = OSNumber::withNumber(ifaceId, 64u)) {
                    ids->setObject(num);
                    num->release();
                    fb->setProperty(kIOFBI2CInterfaceIDsKey, ids);
                }
                ids->release();
            }
            IOLockLock(lk);
            h.i2cIface = i2c;
            IOLockUnlock(lk);
        } else {
            i2c->release();
        }
    }

    // Attach GarnetDisplayParameterHandler unless disabled by garnet-ddc=0.
    if (policy.ddcParamHandlerEnabled) {
        GarnetDisplayParameterHandler *handler = GarnetDisplayParameterHandler::withHead(cfg.headIndex);
        if (handler) {
            if (handler->attach(fb)) {
                handler->registerService();
                IOLockLock(lk);
                h.paramHandler = handler;
                IOLockUnlock(lk);
            } else {
                handler->release();
            }
        }
    }
#endif

    if (policy.ddcParamHandlerEnabled) {
        schedule_head_worker(h, 0u);
    }

    DDCLOG("head %u attached (%s %s=%u id=%#llx nativeParams=%u edm=%u)",
           cfg.headIndex, cfg.isDp ? "DP" : "HDMI",
           cfg.isDp ? "aux" : "ddc",
           cfg.isDp ? static_cast<unsigned>(cfg.auxInst) : static_cast<unsigned>(cfg.ddcLine),
           static_cast<unsigned long long>(ifaceId),
           policy.ddcParamHandlerEnabled ? 1u : 0u,
           policy.edmCapabilityTag ? 1u : 0u);
    return true;
}

void garnet_ddc_detach_display(uint32_t headIndex) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    quiesce_head(h);

    IOService *fb = nullptr;
    IOService *i2c = nullptr;
#if !GARNET_BOOTKC_LATEBIND
    IODisplay *disp = nullptr;
    GarnetDisplayParameterHandler *handler = nullptr;
#endif
    thread_call_t call = nullptr;

    IOLockLock(lk);
    h.attached = false;
    h.dpmsBlanked = false;
    h.probePending = false;
    h.paramsPublished = false;
    h.ddc.reset_for_disconnect();
    fb = h.fb;        h.fb = nullptr;
    i2c = h.i2cIface; h.i2cIface = nullptr;
#if !GARNET_BOOTKC_LATEBIND
    disp = h.display;         h.display = nullptr;
    handler = h.paramHandler; h.paramHandler = nullptr;
#endif
    call = __atomic_exchange_n(&h.workerCall, nullptr, __ATOMIC_ACQ_REL);
    IOLockUnlock(lk);

    if (call) {
        (void)thread_call_cancel(call);
        (void)thread_call_free(call);
    }
#if !GARNET_BOOTKC_LATEBIND
    if (handler) {
        if (fb) handler->detach(fb);
        handler->release();
    }
#endif
    if (i2c) {
        if (fb) {
            fb->removeProperty(kIOFBI2CInterfaceIDsKey);
            i2c->detach(fb);
        }
        i2c->release();
    }
#if !GARNET_BOOTKC_LATEBIND
    if (disp) disp->release();
#endif
    if (fb) fb->release();
}

void garnet_ddc_on_hpd(uint32_t headIndex, bool connected, const GarnetDdcHeadConfig *updatedCfg) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    if (!connected) {
        quiesce_head(h);
        IOLockLock(lk);
        h.ddc.reset_for_disconnect();
        h.paramsPublished = false;
        h.probePending = false;
        IOLockUnlock(lk);
        return;
    }

    IOLockLock(lk);
    const bool attached = h.attached;
    const bool rearm = attached && !h.dpmsBlanked;
    if (attached) {
        if (updatedCfg) {
            h.bus.isDp = updatedCfg->isDp;
            h.bus.ddcLine = updatedCfg->ddcLine;
            h.bus.auxInst = updatedCfg->auxInst;
            h.bus.hpdInst = updatedCfg->hpdInst;
            h.bus.mstActive = updatedCfg->mstActive;
            h.ddc.set_hdr10_active(updatedCfg->hdr10Active);
        }
        if (rearm) {
            h.ddc.on_hpd_reconnect_or_wake();
            h.probePending = h.policy.ddcParamHandlerEnabled;
        }
    }
    IOLockUnlock(lk);

    if (rearm) {
        h.quiesce.rearm();
        if (h.policy.ddcParamHandlerEnabled) {
            schedule_head_worker(h, rdna4ddc::kPostWakeSettleMs);
        }
    }
}

void garnet_ddc_on_s3_suspend(uint32_t headIndex) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    quiesce_head(h);
}

void garnet_ddc_on_s3_resume(uint32_t headIndex) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    IOLockLock(lk);
    const bool attached = h.attached;
    const bool rearm = attached && !h.dpmsBlanked;
    const bool wantProbe = rearm && h.policy.ddcParamHandlerEnabled;
    if (rearm) {
        h.ddc.on_hpd_reconnect_or_wake();
        if (wantProbe) h.probePending = true;
    }
    IOLockUnlock(lk);

    if (rearm) {
        h.quiesce.rearm();
        if (wantProbe) {
            schedule_head_worker(h, rdna4ddc::kPostWakeSettleMs);
        }
    }
}

void garnet_ddc_on_dpms(uint32_t headIndex, bool blanked) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    if (blanked) {
        IOLockLock(lk);
        h.dpmsBlanked = true;
        IOLockUnlock(lk);
        quiesce_head(h);
        return;
    }

    IOLockLock(lk);
    h.dpmsBlanked = false;
    const bool rearm = h.attached;
    const bool wantProbe = rearm && h.policy.ddcParamHandlerEnabled;
    if (rearm) {
        h.ddc.on_hpd_reconnect_or_wake();
        if (wantProbe) h.probePending = true;
    }
    IOLockUnlock(lk);

    if (rearm) {
        h.quiesce.rearm();
        if (wantProbe) schedule_head_worker(h, rdna4ddc::kPostWakeSettleMs);
    }
}

void garnet_ddc_set_hdr_active(uint32_t headIndex, bool hdr10Active) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    IOLockLock(lk);
    h.ddc.set_hdr10_active(hdr10Active);
    IOLockUnlock(lk);
}

IOReturn garnet_ddc_do_i2c_request(uint32_t headIndex, IOI2CRequest *request) {
    return execute_i2c_request_for_head(headIndex, request, /*fromUserspace=*/false);
}

void garnet_ddc_detach_all() {
    for (uint32_t i = 0u; i < rdna4ddc::kMaxHeads; ++i) {
        garnet_ddc_detach_display(i);
    }
    rdna4dcn::ddc_transport_shutdown();
}
