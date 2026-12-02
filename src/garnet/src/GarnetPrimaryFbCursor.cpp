// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbCursor.cpp: Hardware cursor VRAM slot lifecycle, ARGB staging
// buffer packing, setCursorImage/setCursorState, and post-modeset/post-DPMS
// cursor reprogramming on fVblOtg.

#include "GarnetPrimaryFramebufferInternal.hpp"

#if !GARNET_BOOTKC_LATEBIND

#include <IOKit/IOLib.h>
#include <string.h>

#include "amd/amdgpu_gmc.h"
#include "amd/amdgpu_log.h"
#include "amd/native_s1c.h"
#include "dcn/dcn41_cursor_pure.h"

bool AMDGarnetPrimaryFramebuffer::initCursorSlot(GarnetDriver *driver) {
    if (!driver || !driver->bringupContext() || !driver->deviceContext() || !fFbLock) return false;
    IOLockLock(fFbLock);
    if (fCursorReady) { IOLockUnlock(fFbLock); return true; }
    IOLockUnlock(fFbLock);

    amdgpu::VRAMAllocation a {};
    if (!amdgpu::n1c_vram_alloc_excl(*driver->bringupContext(),
                                     rdna4cursor::kCursorSlotBytes,
                                     rdna4cursor::kCursorSlotAlign, &a)) {
        return false;
    }
    uint32_t *stage = static_cast<uint32_t *>(IOMalloc(rdna4cursor::kCursorSlotBytes));
    if (!stage) {
        amdgpu::n1c_vram_free_excl(*driver->bringupContext(), a);
        return false;
    }
    bzero(stage, rdna4cursor::kCursorSlotBytes);

    IOLockLock(fFbLock);
    fCursorVram  = a;
    fCursorStage = stage;
    fCursorReady = true;
    IOLockUnlock(fFbLock);
    return true;
}

void AMDGarnetPrimaryFramebuffer::teardownCursorSlot() {
    amdgpu::VRAMAllocation a {};
    uint32_t *stage = nullptr;
    if (fFbLock) {
        IOLockLock(fFbLock);
        fCursorVisible = false;
        fCursorReady   = false;
        a = fCursorVram;
        fCursorVram = amdgpu::VRAMAllocation{};
        stage = fCursorStage;
        fCursorStage = nullptr;
        IOLockUnlock(fFbLock);
    }
    if (stage) IOFree(stage, rdna4cursor::kCursorSlotBytes);
    if (a.size != 0ull) {
        if (IOService *svc = garnet_driver_service_retained()) {
            amdgpu::n1c_vram_free_excl(*static_cast<GarnetDriver *>(svc)->bringupContext(), a);
            svc->release();
        }
    }
}

void AMDGarnetPrimaryFramebuffer::programCursorHardwareLocked() {
    if (!fCursorReady || fCursorVram.gpu_va == 0ull) return;
    IOService *svc = garnet_driver_service_retained();
    if (!svc) return;
    GarnetDriver *drv = static_cast<GarnetDriver *>(svc);
    auto *dev = drv->deviceContext();
    if (!dev || !dev->rmmio) { svc->release(); return; }

    const uint32_t pipe = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
    const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
                                 ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
                                 : rdna4aux::kDefaultDmuSeg2Base;

    rdna4_display_fast_txn txn(false, getRegistryEntryID());
    if (txn.ok) {
        const uint32_t ctrl = rdna4cursor::cursor_control_word(fCursorVisible, fCursorW ? fCursorW : 64u);
        const uint32_t sizeW = fCursorW ? (fCursorW - 1u) : 63u;
        const uint32_t sizeH = fCursorH ? (fCursorH - 1u) : 63u;
        const uint32_t px = fCursorX >= 0 ? static_cast<uint32_t>(fCursorX) : 0u;
        const uint32_t py = fCursorY >= 0 ? static_cast<uint32_t>(fCursorY) : 0u;
        const uint32_t hx = fCursorX < 0 ? static_cast<uint32_t>(-fCursorX) : fCursorHotX;
        const uint32_t hy = fCursorY < 0 ? static_cast<uint32_t>(-fCursorY) : fCursorHotY;

        drv->mmioWrite32(dmuSeg2 + rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorAddr),
                         static_cast<uint32_t>(fCursorVram.gpu_va & 0xFFFFFFFFull));
        drv->mmioWrite32(dmuSeg2 + rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorAddrHigh),
                         static_cast<uint32_t>(fCursorVram.gpu_va >> 32));
        drv->mmioWrite32(dmuSeg2 + rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorSize),
                         (sizeW << 16) | sizeH);
        drv->mmioWrite32(dmuSeg2 + rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorPosition),
                         (px << 16) | py);
        drv->mmioWrite32(dmuSeg2 + rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorHotSpot),
                         (hx << 16) | hy);
        drv->mmioWrite32(dmuSeg2 + rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpCursorControl),
                         ctrl);
    }
    svc->release();
}

void AMDGarnetPrimaryFramebuffer::reprogramCursorAfterModeset() {
    if (!fFbLock) return;
    IOLockLock(fFbLock);
    if (fCursorReady && fCursorVisible) {
        programCursorHardwareLocked();
    }
    IOLockUnlock(fFbLock);
}

IOReturn AMDGarnetPrimaryFramebuffer::setCursorImage(void *cursorImage) {
    if (!cursorImage || !fFbLock) return kIOReturnBadArgument;
    IOHardwareCursorDescriptor desc {};
    bzero(&desc, sizeof(desc));
    desc.majorVersion   = kHardwareCursorDescriptorMajorVersion;
    desc.minorVersion   = kHardwareCursorDescriptorMinorVersion;
    desc.height         = rdna4cursor::kCursorMaxDim;
    desc.width          = rdna4cursor::kCursorMaxDim;
    desc.bitDepth       = 32u;
    desc.supportedSpecialEncodings = 0u;

    IOHardwareCursorInfo info {};
    bzero(&info, sizeof(info));
    info.majorVersion = kHardwareCursorInfoMajorVersion;
    info.minorVersion = kHardwareCursorInfoMinorVersion;

    IOLockLock(fFbLock);
    if (!fCursorReady || !fCursorStage) {
        IOLockUnlock(fFbLock);
        return kIOReturnUnsupported;
    }
    info.hardwareCursorData = reinterpret_cast<UInt8 *>(fCursorStage);
    const bool conv = convertCursorImage(cursorImage, &desc, &info);
    if (!conv || info.cursorWidth == 0u || info.cursorHeight == 0u) {
        IOLockUnlock(fFbLock);
        return kIOReturnUnsupported;
    }

    fCursorW = info.cursorWidth <= rdna4cursor::kCursorMaxDim ? info.cursorWidth : rdna4cursor::kCursorMaxDim;
    fCursorH = info.cursorHeight <= rdna4cursor::kCursorMaxDim ? info.cursorHeight : rdna4cursor::kCursorMaxDim;

    if (IOService *svc = garnet_driver_service_retained()) {
        GarnetDriver *drv = static_cast<GarnetDriver *>(svc);
        auto *dev = drv->deviceContext();
        auto *bc  = drv->bringupContext();
        if (dev && bc && fCursorVram.gpu_va >= bc->gmc.vram_start) {
            const uint64_t off = fCursorVram.gpu_va - bc->gmc.vram_start;
            if (amdgpu::bar0_range_ok(*dev, off, rdna4cursor::kCursorSlotBytes)) {
                amdgpu::bar0_memcpy_to_vram(*dev, off, fCursorStage, rdna4cursor::kCursorSlotBytes);
                amdgpu::storeFence();
                (void)amdgpu::gmc_hdp_flush(*dev);
            }
        }
        svc->release();
    }
    programCursorHardwareLocked();
    IOLockUnlock(fFbLock);
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::setCursorState(SInt32 x, SInt32 y, bool visible) {
    if (!fFbLock) return kIOReturnNotReady;
    IOLockLock(fFbLock);
    if (!fCursorReady) {
        IOLockUnlock(fFbLock);
        return kIOReturnUnsupported;
    }
    fCursorX       = x;
    fCursorY       = y;
    fCursorVisible = visible;
    programCursorHardwareLocked();
    IOLockUnlock(fFbLock);
    return kIOReturnSuccess;
}

#endif /* !GARNET_BOOTKC_LATEBIND */
