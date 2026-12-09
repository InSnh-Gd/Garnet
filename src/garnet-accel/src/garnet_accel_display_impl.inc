// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Display machine, memory-map hooks, and snapshot-backed GarnetFramebuffer.

// ---- GarnetDisplayMachine ----

bool GarnetDisplayMachine::displayModeWillChange() {
    return true;
}

bool GarnetDisplayMachine::displayModeDidChange() {
    return true;
}

// ---- GarnetMemoryMap ----

static bool garnet_mm_dispatch(uint32_t op, void *obj) {
    const bool ok = !garnet_aux_killed() && gOps != nullptr && gCtx != nullptr;
    const bool haveHook = ok && gOps->mm_hook != nullptr;
    const int rc = haveHook ? gOps->mm_hook(gCtx, op, obj) : -1;
    garnet_trace(GARNET_TR_MM, op, static_cast<uint64_t>(static_cast<int64_t>(rc)));
    return garnetaccel::mm_result(ok, haveHook, rc);
}

void GarnetMemoryMap::free() {
    (void)garnet_mm_dispatch(GARNET_MM_FREE, this);
    IOAccelMemoryMap::free();
}

bool GarnetMemoryMap::commitIntoGPUPageTable() {
    return garnet_mm_dispatch(GARNET_MM_COMMIT, this);
}

bool GarnetMemoryMap::releaseFromGPUPageTable() {
    return garnet_mm_dispatch(GARNET_MM_RELEASE, this);
}

bool GarnetMemoryMap::updateGPUPageTable() {
    return garnet_mm_dispatch(GARNET_MM_UPDATE, this);
}

// ---- GarnetFramebuffer ----

bool GarnetFramebuffer::start(IOService *provider) {
    const bool auxOn = !garnet_aux_killed();

    uint32_t dualVal = 1u, mwsVal = 0u, m6Val = 0u;
    const bool dualPresent = PE_parse_boot_argn("garnet-dual-display", &dualVal, sizeof(dualVal));
    const bool mwsPresent  = PE_parse_boot_argn("garnet-metal-ws", &mwsVal, sizeof(mwsVal));
    const bool m6Present   = PE_parse_boot_argn("garnet-m6", &m6Val, sizeof(m6Val));
    const bool mwsBlocks   = garnetaccel::fb_secondary_blocked(
        dualPresent, dualVal, mwsPresent, mwsVal, m6Present, m6Val);

    const bool isNub = provider != nullptr &&
                       provider->getMetaClass() != nullptr &&
                       strcmp(provider->getMetaClass()->getClassName(), GARNET_DISP_NUB_CLASS) == 0;

    const bool layoutOk = (auxOn && !mwsBlocks && isNub) ? run_layout_gate() : false;

    const GarnetDispOps *ops = nullptr;
    uint32_t opsVerdict = GARNET_DOV_NULL;
    int snapRc = -1;
    uint32_t snapVerdict = GARNET_DSV_NULL;
    GarnetDispSnap snap {};

    if (layoutOk) {
        const IOReturn fnRc = provider->callPlatformFunction(
            GARNET_DISP_FN_SYMBOL, false, &ops, nullptr, nullptr, nullptr);
        if (fnRc == kIOReturnSuccess) {
            OSNumber *idxNum = OSDynamicCast(OSNumber, provider->getProperty(GARNET_DISP_INDEX_KEY));
            const uint32_t pidx = garnetaccel::fb_provider_index(
                idxNum != nullptr, idxNum ? idxNum->unsigned32BitValue() : 0u);
            opsVerdict = garnetdisp_ops_check_for(ops, pidx);
            if (opsVerdict == GARNET_DOV_OK) {
                snapRc = ops->snapshot(provider, &snap);
                if (snapRc == 0) {
                    snapVerdict = garnetaccel::fb_snap_for_index_ops(ops, &snap, pidx);
                }
            }
        }
    }

    const garnetaccel::FbStartVerdict verdict = garnetaccel::fb_start_verdict(
        auxOn, mwsBlocks, isNub, layoutOk, opsVerdict, snapRc, snapVerdict);
    if (verdict != garnetaccel::kFbStartOk) {
        if (ops && ops->trace) {
            ops->trace(GARNET_DTR_START_REFUSED, static_cast<uint64_t>(verdict),
                       static_cast<uint64_t>(snapVerdict));
        }
        return false;
    }

    fOps = ops;
    fNub = provider;
    fSnap = snap;
    fPowerState = 2u;
    fConnPower = 1u;

    const bool started = IOFramebuffer::start(provider);
    if (started && fOps && fOps->trace) {
        fOps->trace(GARNET_DTR_START_OK, reinterpret_cast<uintptr_t>(this), fSnap.index);
    }
    return started;
}

void GarnetFramebuffer::initForPM() {
    uint32_t s3Val = 0u;
    const bool allowS3 = PE_parse_boot_argn("garnet-s3", &s3Val, sizeof(s3Val)) && s3Val == 1u;
    const IOPMPowerFlags wakeCaps =
        kIOPMPowerOn | kIOPMDeviceUsable | kIOPMMaxPerformance |
        (allowS3 ? 0u : kIOPMPreventSystemSleep);

    static IOPMPowerState states[3] = {
        { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, kIOPMDoze, kIOPMDoze, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, 0, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    states[2].capabilityFlags = wakeCaps;
    registerPowerDriver(this, states, 3);
}

IOReturn GarnetFramebuffer::enableController() {
    if (garnet_aux_killed() || !fOps) return kIOReturnUnsupported;
    initForPM();
    if (fOps->trace) {
        fOps->trace(GARNET_DTR_ENABLE, reinterpret_cast<uintptr_t>(this), fSnap.index);
    }
    return kIOReturnSuccess;
}

IODeviceMemory *GarnetFramebuffer::getApertureRange(IOPixelAperture aperture) {
    garnetaccel::FbAperture ap {};
    if (garnet_aux_killed() || !garnetaccel::fb_aperture(&fSnap, aperture, &ap)) {
        return nullptr;
    }
    return IODeviceMemory::withRange(ap.phys, ap.len);
}

IODeviceMemory *GarnetFramebuffer::getVRAMRange() {
    return getApertureRange(kIOFBSystemAperture);
}

const char *GarnetFramebuffer::getPixelFormats() {
    static const char kFormats[] = IO32BitDirectPixels "\0";
    return kFormats;
}

IOItemCount GarnetFramebuffer::getDisplayModeCount() {
    return garnetaccel::fb_mode_count();
}

IOReturn GarnetFramebuffer::getDisplayModes(IODisplayModeID *allDisplayModes) {
    if (!allDisplayModes) return kIOReturnBadArgument;
    allDisplayModes[0] = static_cast<IODisplayModeID>(garnetaccel::kFbModeId);
    return kIOReturnSuccess;
}

IOReturn GarnetFramebuffer::getInformationForDisplayMode(IODisplayModeID displayMode,
                                                         IODisplayModeInformation *info) {
    garnetaccel::FbModeInfo mi {};
    if (!info || !garnetaccel::fb_mode_info(&fSnap, displayMode, &mi)) {
        return kIOReturnBadArgument;
    }
    memset(info, 0, sizeof(*info));
    info->nominalWidth = mi.width;
    info->nominalHeight = mi.height;
    info->refreshRate = mi.refresh1616;
    info->maxDepthIndex = mi.maxDepthIndex;
    info->flags = mi.flags;
    return kIOReturnSuccess;
}

UInt64 GarnetFramebuffer::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) {
    return 0u;
}

IOReturn GarnetFramebuffer::getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
                                                IOPixelAperture aperture,
                                                IOPixelInformation *pixelInfo) {
    garnetaccel::FbPixelInfo pi {};
    if (!pixelInfo || !garnetaccel::fb_pixel_info(&fSnap, displayMode, depth, aperture, &pi)) {
        return kIOReturnBadArgument;
    }
    memset(pixelInfo, 0, sizeof(*pixelInfo));
    pixelInfo->bytesPerRow = pi.bytesPerRow;
    pixelInfo->bitsPerPixel = pi.bitsPerPixel;
    pixelInfo->pixelType = pi.pixelType;
    pixelInfo->componentCount = pi.componentCount;
    pixelInfo->bitsPerComponent = pi.bitsPerComponent;
    pixelInfo->componentMasks[0] = pi.maskR;
    pixelInfo->componentMasks[1] = pi.maskG;
    pixelInfo->componentMasks[2] = pi.maskB;
    pixelInfo->activeWidth = pi.activeWidth;
    pixelInfo->activeHeight = pi.activeHeight;
    memcpy(pixelInfo->pixelFormat, pi.pixelFormat, sizeof(pixelInfo->pixelFormat));
    return kIOReturnSuccess;
}

IOReturn GarnetFramebuffer::getCurrentDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) {
    if (displayMode) *displayMode = static_cast<IODisplayModeID>(garnetaccel::kFbModeId);
    if (depth) *depth = 0;
    return kIOReturnSuccess;
}

IOReturn GarnetFramebuffer::setDisplayMode(IODisplayModeID displayMode, IOIndex depth) {
    if (fOps && fOps->trace) {
        fOps->trace(GARNET_DTR_SETMODE, static_cast<uint64_t>(displayMode),
                    static_cast<uint64_t>(depth));
    }
    return garnetaccel::fb_mode_ok(displayMode, depth) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn GarnetFramebuffer::getStartupDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) {
    return getCurrentDisplayMode(displayMode, depth);
}

IOReturn GarnetFramebuffer::setAttribute(IOSelect attribute, uintptr_t value) {
    if (garnetaccel::fb_power_attr(attribute)) {
        const uint32_t next = static_cast<uint32_t>(value);
        if (next < 2u) {
            handleEvent(kIOFBNotifyWillPowerOff, nullptr);
        }
        fPowerState = next;
        const uint32_t eff = garnetaccel::fb_effective_power(fPowerState, fConnPower);
        if (fOps && fOps->power) {
            (void)fOps->power(fNub, eff);
        }
        if (fOps && fOps->trace) {
            fOps->trace(GARNET_DTR_POWER, eff, fSnap.index);
        }
        if (next >= 2u) {
            handleEvent(kIOFBNotifyDidPowerOn, nullptr);
        }
        return kIOReturnSuccess;
    }
    return IOFramebuffer::setAttribute(attribute, value);
}

IOReturn GarnetFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value) {
    uint64_t out = 0u;
    const garnetaccel::FbAttrAction act = garnetaccel::fb_attr(attribute, &out);
    if (act == garnetaccel::kFbAttrHandled) {
        if (!value) return kIOReturnBadArgument;
        *value = static_cast<uintptr_t>(out);
        return kIOReturnSuccess;
    }
    if (act == garnetaccel::kFbAttrUnsupported) {
        return kIOReturnUnsupported;
    }
    return IOFramebuffer::getAttribute(attribute, value);
}

IOItemCount GarnetFramebuffer::getConnectionCount() {
    return 1u;
}

IOReturn GarnetFramebuffer::setAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                                      uintptr_t value) {
    if (connectIndex == 0 && garnetaccel::fb_power_attr(attribute)) {
        fConnPower = static_cast<uint32_t>(value);
        const uint32_t eff = garnetaccel::fb_effective_power(fPowerState, fConnPower);
        if (fOps && fOps->power) {
            (void)fOps->power(fNub, eff);
        }
        return kIOReturnSuccess;
    }
    return IOFramebuffer::setAttributeForConnection(connectIndex, attribute, value);
}

IOReturn GarnetFramebuffer::getAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                                      uintptr_t *value) {
    uint64_t out = 0u;
    const garnetaccel::FbAttrAction act =
        garnetaccel::fb_connection_attr(connectIndex, attribute, fSnap.edidLen, &out);
    if (act == garnetaccel::kFbAttrHandled) {
        if (value && attribute != garnetaccel::kFbAttrHLDDC) {
            *value = static_cast<uintptr_t>(out);
        }
        return kIOReturnSuccess;
    }
    if (act == garnetaccel::kFbAttrUnsupported) {
        return kIOReturnUnsupported;
    }
    return IOFramebuffer::getAttributeForConnection(connectIndex, attribute, value);
}

bool GarnetFramebuffer::hasDDCConnect(IOIndex connectIndex) {
    return garnetaccel::fb_has_ddc(connectIndex, fSnap.edidLen);
}

IOReturn GarnetFramebuffer::getDDCBlock(IOIndex connectIndex, UInt32 blockNumber,
                                        IOSelect blockType, IOOptionBits,
                                        UInt8 *data, IOByteCount *length) {
    if (!data || !length) return kIOReturnBadArgument;
    uint64_t len = static_cast<uint64_t>(*length);
    if (!garnetaccel::fb_ddc_block(&fSnap, connectIndex, blockNumber, blockType, data, &len)) {
        return kIOReturnUnsupported;
    }
    *length = static_cast<IOByteCount>(len);
    return kIOReturnSuccess;
}
