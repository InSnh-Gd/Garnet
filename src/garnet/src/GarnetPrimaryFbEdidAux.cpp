// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbEdidAux.cpp: Active OTG/output detection (assigning fVblOtg),
// provider EDID fallback, live DP AUX E-DDC (up to 4 blocks / 512 B) + HDMI
// DC_I2C DDC readback (dcn41_ddc_pad_pure.h + rdna4dcn::ddcEdidRead), DPCD /
// HDMI CTA / SCDC capability decoding, and IOFBTimingRange publication.

#include "GarnetPrimaryFramebufferInternal.hpp"

#if !GARNET_BOOTKC_LATEBIND

#include <kern/clock.h>
#include <libkern/c++/OSData.h>
#include <string.h>

#include "amd/amdgpu_log.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_ddc_pad_pure.h"
#include "dcn/dcn41_modeset.h"
#include "dcn/dp_edid_aux.h"

using namespace garnet_primary_fb_internal;

bool AMDGarnetPrimaryFramebuffer::loadProviderEdidLocked() {
    if (!fPci) return false;
    const char *keys[3] = { "AAPL00,override-no-connect", "EDID", "IODisplayEDID" };
    for (unsigned i = 0u; i < 3u; ++i) {
        OSObject *obj = fPci->copyProperty(keys[i]);
        if (!obj) continue;
        OSData *data = OSDynamicCast(OSData, obj);
        if (data && data->getLength() >= rdna4edidmodes::BlockSize) {
            const size_t len = data->getLength() <= sizeof(fEdid) ? data->getLength() : sizeof(fEdid);
            const uint8_t *bytes = static_cast<const uint8_t *>(data->getBytesNoCopy());
            if (bytes && rdna4edidmodes::baseBlockValid(bytes)) {
                memcpy(fEdid, bytes, len);
                fEdidLen = len;
                obj->release();
                return true;
            }
        }
        obj->release();
    }
    return false;
}

bool AMDGarnetPrimaryFramebuffer::detectLiveOutputLocked(GarnetDriver *driver, rdna4aux::ActiveOutput *out) {
    if (out) *out = rdna4aux::ActiveOutput{};
    if (!driver || !driver->deviceContext() || !driver->deviceContext()->rmmio) return false;

    auto *dev = driver->deviceContext();
    const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
                                 ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
                                 : rdna4aux::kDefaultDmuSeg2Base;

    struct AuxIoCtx {
        GarnetDriver *drv;
        uint32_t      seg2;
    } ioCtx { driver, dmuSeg2 };

    rdna4aux::Io io {};
    io.cookie = &ioCtx;
    io.read = [](void *c, uint32_t off) -> uint32_t {
        const auto *ctx = static_cast<const AuxIoCtx *>(c);
        return ctx->drv->mmioRead32(ctx->seg2 + off);
    };
    io.write = [](void *c, uint32_t off, uint32_t val) -> bool {
        const auto *ctx = static_cast<const AuxIoCtx *>(c);
        ctx->drv->mmioWrite32(ctx->seg2 + off, val);
        return true;
    };
    io.nowUs = [](void *) -> uint64_t {
        uint64_t ns = 0ull;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000ull;
    };
    io.delayUs = [](void *, uint32_t us) { IODelay(us); };

    const uint64_t consoleVramOff = (fConsolePhys >= fBar0Phys && fBar0Phys != 0ull)
                                        ? (fConsolePhys - fBar0Phys)
                                        : rdna4aux::kNoConsoleVramOff;
    const rdna4aux::ActiveOutput live = rdna4aux::detectActiveOutput(io, consoleVramOff);
    if (!live.found || live.otg >= 4u) return false;

    fActiveOutput = live;
    __atomic_store_n(&fVblOtg, live.otg, __ATOMIC_RELEASE);
    fIsDp    = live.isDp;
    fHpdPin  = (live.hpd < 4u) ? live.hpd : 0u;
    fAuxInst = live.auxValid ? live.aux : fHpdPin;
    fDdcLine = (live.link < 4u) ? live.link : ((live.dig < 4u) ? live.dig : fHpdPin);

    if (live.isDp) {
        const uint32_t db = live.dig * rdna4modeset::kSeg2DigStride;
        const uint32_t pf = driver->mmioRead32(dmuSeg2 + rdna4modeset::kSeg2Dp0PixelFormat + db);
        fLinkBpc = rdna4modeset::decodeDpPixelFormatBpc(pf);
        if (live.auxValid) {
            rdna4aux::DpcdCaps caps {};
            if (rdna4aux::readDpcdCaps(io, live.aux, live.hpd, &caps) == rdna4aux::kOk && caps.valid) {
                fDpcdCaps = caps;
                if (caps.curLinkBwSet != 0u) fTrainedLinkRate = caps.curLinkBwSet;
                if (caps.curLaneCountSet != 0u) fTrainedLanes = caps.curLaneCountSet;
            }
        }
    }

    if (out) *out = live;
    RDNA4LOG("primary-fb: detected live output OTG%u DIG%u link=%u %s hpd=%u aux=%u(valid=%u) ddc=%u bpc=%u",
             live.otg, live.dig, live.link, live.isDp ? "DP" : "HDMI/TMDS",
             live.hpd, live.aux, live.auxValid ? 1u : 0u, fDdcLine, static_cast<unsigned>(fLinkBpc));
    return true;
}

bool AMDGarnetPrimaryFramebuffer::refreshLiveEdidLocked(GarnetDriver *driver) {
    if (!driver || !driver->deviceContext() || !driver->deviceContext()->rmmio) return false;
    auto *dev = driver->deviceContext();
    const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
                                 ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
                                 : rdna4aux::kDefaultDmuSeg2Base;

    rdna4aux::ActiveOutput live {};
    const bool haveLive = detectLiveOutputLocked(driver, &live);

    struct AuxIoCtx {
        GarnetDriver *drv;
        uint32_t      seg2;
    } ioCtx { driver, dmuSeg2 };

    rdna4aux::Io io {};
    io.cookie = &ioCtx;
    io.read = [](void *c, uint32_t off) -> uint32_t {
        const auto *ctx = static_cast<const AuxIoCtx *>(c);
        return ctx->drv->mmioRead32(ctx->seg2 + off);
    };
    io.write = [](void *c, uint32_t off, uint32_t val) -> bool {
        const auto *ctx = static_cast<const AuxIoCtx *>(c);
        ctx->drv->mmioWrite32(ctx->seg2 + off, val);
        return true;
    };
    io.nowUs = [](void *) -> uint64_t {
        uint64_t ns = 0ull;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000ull;
    };
    io.delayUs = [](void *, uint32_t us) { IODelay(us); };

    // 1. DisplayPort E-DDC readback over DP AUX (up to 4 blocks = 512 bytes).
    if (!haveLive || live.isDp) {
        uint8_t buf[512] {};
        if (haveLive && live.isDp && live.auxValid) {
            size_t got = 0u;
            if (rdna4aux::readEdidOverAux(io, live.aux, live.hpd, buf, rdna4edidmodes::MaxBlocks, &got) == rdna4aux::kOk &&
                got >= rdna4edidmodes::BlockSize && rdna4edidmodes::baseBlockValid(buf)) {
                memcpy(fEdid, buf, got);
                fEdidLen = got;
                fIsDp    = true;
                fAuxInst = live.aux;
                fHpdPin  = live.hpd;
                fDdcLine = (live.link < 4u) ? live.link : live.aux;
                fDisplayConnected = true;
                return true;
            }
        }
        for (uint32_t aux = 0u; aux < 4u; ++aux) {
            const uint32_t hpdReg = rdna4hpd::hpd_status_reg(aux);
            const uint32_t hpdVal = driver->mmioRead32(dmuSeg2 + hpdReg);
            if (hpdVal == 0xFFFFFFFFu || !rdna4hpd::hpd_sense_connected(hpdVal)) continue;

            size_t got = 0u;
            if (rdna4aux::readEdidOverAux(io, aux, aux, buf, rdna4edidmodes::MaxBlocks, &got) == rdna4aux::kOk &&
                got >= rdna4edidmodes::BlockSize && rdna4edidmodes::baseBlockValid(buf)) {
                memcpy(fEdid, buf, got);
                fEdidLen = got;
                fIsDp    = true;
                fAuxInst = aux;
                fHpdPin  = aux;
                fDdcLine = aux;
                fDisplayConnected = true;
                return true;
            }
        }
    }

    // 2. HDMI / DVI I2C DDC readback via DCN DC_I2C engine + DDC pad routing.
    if (rdna4dcn::bind(driver) == 0u) {
        uint32_t probeOrder[rdna4ddcpad::kMaxDdcLines] {};
        const uint32_t hpdHint  = haveLive ? live.hpd  : 0u;
        const uint32_t linkHint = haveLive ? live.link : 0u;
        const uint32_t nProbe = rdna4ddcpad::build_ddc_probe_order(hpdHint, linkHint, -1, probeOrder);

        PrimaryHwCookie padCookie { driver, &fActiveOutput, "primaryfb-ddcpad" };
        const rdna4ddcpad::DdcPadHw padHw = make_ddc_pad_hw(&padCookie);

        uint8_t edid256[256] {};
        for (uint32_t idx = 0u; idx < nProbe; ++idx) {
            const uint32_t line = probeOrder[idx];
            if (haveLive && !live.isDp) {
                bool isAux = false;
                if (rdna4ddcpad::is_ddc_pad_aux(padHw, static_cast<uint8_t>(line), &isAux) && isAux) {
                    rdna4_display_txn padTxn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
                    if (padTxn.ok) {
                        (void)rdna4ddcpad::set_ddc_pad_mode(padHw, static_cast<uint8_t>(line), /*i2cMode=*/true);
                    }
                }
            }
            bzero(edid256, sizeof(edid256));
            if (rdna4dcn::ddcEdidRead(driver, line, edid256) && rdna4edidmodes::baseBlockValid(edid256)) {
                const bool extValid = (edid256[126] >= 1u) && rdna4edidmodes::blockChecksumOk(edid256 + 128u);
                const size_t got = extValid ? 256u : 128u;
                memcpy(fEdid, edid256, got);
                fEdidLen = got;
                fIsDp    = false;
                fDdcLine = line;
                if (haveLive) {
                    fHpdPin = (live.hpd < 4u) ? live.hpd : line;
                } else {
                    fHpdPin = line;
                }
                fDisplayConnected = true;

                // Probe SCDC sink version on HDMI 2.0+ sinks so runtime modeset knows scrambling/FRL readiness.
                (void)rdna4hdmiauto::parse_hdmi_cta_caps(fEdid, fEdidLen, &fHdmiCaps);
                fScdcProbe = rdna4hdmiauto::ScdcProbe{};
                if (fHdmiCaps.valid && fHdmiCaps.scdcPresent) {
                    uint8_t scdcVer = 0u;
                    fScdcProbe.attempted = true;
                    if (rdna4dcn::scdcProbeLine(driver, line, &scdcVer)) {
                        fScdcProbe.readable    = true;
                        fScdcProbe.sinkVersion = scdcVer;
                    }
                }
                RDNA4LOG("primary-fb: read live HDMI DDC EDID (%zu B) on line=%u scdc=%u(ver=%u)",
                         got, line, fScdcProbe.readable ? 1u : 0u, static_cast<unsigned>(fScdcProbe.sinkVersion));
                return true;
            }
        }
    }

    return false;
}

void AMDGarnetPrimaryFramebuffer::decodeEdidCapsLocked() {
    fCtaCaps = rdna4edidmodes::CtaColorCaps{};
    fSinkMaxBpc = 8u;
    if (fEdidLen < rdna4edidmodes::BlockSize || !rdna4edidmodes::baseBlockValid(fEdid)) return;

    // EDID 1.4 byte 20 bits [6:4]: digital color depth (1=6, 2=8, 3=10, 4=12, 5=14, 6=16 bpc).
    if ((fEdid[20] & 0x80u) != 0u) {
        const uint8_t code = (fEdid[20] >> 4) & 0x07u;
        if (code == 3u) fSinkMaxBpc = 10u;
        else if (code >= 4u) fSinkMaxBpc = 12u;
        else fSinkMaxBpc = 8u;
    }
    if (fEdidLen >= 256u) {
        rdna4edidmodes::parseCtaColorCaps(fEdid, fEdidLen, &fCtaCaps);
    }
    (void)rdna4hdmiauto::parse_hdmi_cta_caps(fEdid, fEdidLen, &fHdmiCaps);
}

void AMDGarnetPrimaryFramebuffer::publishTimingRangeProperty() {
    if (!fHdrAdvOn || !fFbLock) return;
    IOLockLock(fFbLock);
    const auto caps = rdna4fbprimary::buildTimingRangeCaps(
        fSinkMaxBpc, fLinkBpcCap, fCtaCaps, rdna4edidmodes::MaxPixelClockHz, 32400000000ull);
    IOLockUnlock(fFbLock);

    IODisplayTimingRangeV2 range {};
    bzero(&range, sizeof(range));
    range.maxPixelClock                  = caps.maxPixelClockHz;
    range.supportedPixelEncoding         = caps.supportedPixelEncoding;
    range.supportedBitsPerColorComponent = caps.supportedBitsPerColorComponent;
    range.supportedColorimetryModes      = caps.supportedColorimetryModes;
    range.supportedDynamicRangeModes     = caps.supportedDynamicRangeModes;
    if (OSData *d = OSData::withBytes(&range, sizeof(range))) {
        setProperty("IOFBTimingRange", d);
        d->release();
    }
}

bool AMDGarnetPrimaryFramebuffer::hasDDCConnect(IOIndex connectIndex) {
    if (connectIndex != 0 || !fFbLock) return false;
    IOLockLock(fFbLock);
    const bool ok = fDisplayConnected && fEdidLen >= rdna4edidmodes::BlockSize;
    IOLockUnlock(fFbLock);
    return ok;
}

IOReturn AMDGarnetPrimaryFramebuffer::getDDCBlock(IOIndex connectIndex, UInt32 blockNumber,
                                                   IOSelect blockType, IOOptionBits,
                                                   UInt8 *data, IOByteCount *length) {
    if (connectIndex != 0 || !data || !length || blockType != kIODDCBlockTypeEDID) {
        return kIOReturnBadArgument;
    }
    if (*length < rdna4edidmodes::BlockSize) return kIOReturnNoSpace;
    if (!fFbLock) return kIOReturnNotReady;

    uint8_t blk[rdna4edidmodes::BlockSize] {};
    IOLockLock(fFbLock);
    const bool ok = rdna4fbprimary::sliceDdcBlock(fEdid, fEdidLen, blockNumber, blk);
    IOLockUnlock(fFbLock);
    if (!ok) return kIOReturnNotFound;

    memcpy(data, blk, rdna4edidmodes::BlockSize);
    *length = rdna4edidmodes::BlockSize;
    return kIOReturnSuccess;
}

#endif /* !GARNET_BOOTKC_LATEBIND */
