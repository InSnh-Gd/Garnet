// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbEdidAux.cpp: Provider EDID fallback, live DP AUX / HDMI I2C
// EDID readback, hasDDCConnect/getDDCBlock, CTA-861 capability decoding, and
// IOFBTimingRange property publication.

#include "GarnetPrimaryFramebufferInternal.hpp"

#if !GARNET_BOOTKC_LATEBIND

#include <kern/clock.h>
#include <libkern/c++/OSData.h>
#include <string.h>

#include "amd/amdgpu_log.h"
#include "dcn/dcn41_ddc_pad_pure.h"
#include "dcn/dp_edid_aux.h"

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

bool AMDGarnetPrimaryFramebuffer::refreshLiveEdidLocked(GarnetDriver *driver) {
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

    // Probe connected DP AUX channels 0..3 first (matching GOP active primary connector).
    uint8_t buf[256] {};
    for (uint32_t aux = 0u; aux < 4u; ++aux) {
        const uint32_t hpdReg = rdna4hpd::hpd_status_reg(aux);
        const uint32_t hpdVal = driver->mmioRead32(dmuSeg2 + hpdReg);
        if (hpdVal == 0xFFFFFFFFu || !rdna4hpd::hpd_sense_connected(hpdVal)) continue;

        size_t got = 0u;
        if (rdna4aux::readEdidOverAux(io, aux, aux, buf, sizeof(buf), &got) == rdna4aux::kOk &&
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
}

void AMDGarnetPrimaryFramebuffer::publishTimingRangeProperty() {
    if (!fHdrAdvOn || !fFbLock) return;
    IOLockLock(fFbLock);
    const auto caps = rdna4fbprimary::buildTimingRangeCaps(
        fSinkMaxBpc, fLinkBpcCap, fCtaCaps, rdna4edidmodes::MaxPixelClockHz, 32400000000ull);
    IOLockUnlock(fFbLock);

    IODisplayTimingRangeV2 range {};
    bzero(&range, sizeof(range));
    range.maxPixelClock                 = caps.maxPixelClockHz;
    range.supportedPixelEncoding        = caps.supportedPixelEncoding;
    range.supportedBitsPerColorComponent = caps.supportedBitsPerColorComponent;
    range.supportedColorimetryModes     = caps.supportedColorimetryModes;
    range.supportedDynamicRangeModes    = caps.supportedDynamicRangeModes;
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
