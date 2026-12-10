// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Runtime vtable delegates for GarnetFramebuffer ([14]) and 15-class override
// table wiring when GarnetAccel.kext is built with GARNET_BOOTKC_LATEBIND=1.

void late_fb_init_pm(IOService *svc) {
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
    svc->registerPowerDriver(svc, states, 3);
}

bool late_fb_start(void *self, IOService *provider) {
    const bool auxOn = !late_aux_killed();

    uint32_t dualVal = 1u, mwsVal = 0u, m6Val = 0u;
    const bool dualPresent = PE_parse_boot_argn("garnet-dual-display", &dualVal, sizeof(dualVal));
    const bool mwsPresent  = PE_parse_boot_argn("garnet-metal-ws", &mwsVal, sizeof(mwsVal));
    const bool m6Present   = PE_parse_boot_argn("garnet-m6", &m6Val, sizeof(m6Val));
    const bool mwsBlocks   = garnetaccel::fb_secondary_blocked(
        dualPresent, dualVal, mwsPresent, mwsVal, m6Present, m6Val);

    const bool isNub = provider != nullptr &&
                       provider->getMetaClass() != nullptr &&
                       strcmp(provider->getMetaClass()->getClassName(), GARNET_DISP_NUB_CLASS) == 0;

    const bool layoutOk = (auxOn && !mwsBlocks && isNub) &&
                          __atomic_load_n(&gLate.armed, __ATOMIC_ACQUIRE);

    const GarnetDispOps *ops = nullptr;
    uint32_t opsVerdict = GARNET_DOV_NULL;
    int snapRc = -1;
    uint32_t snapVerdict = GARNET_DSV_NULL;
    LateFbExtra *fe = fb_extra(self);
    bzero(&fe->fSnap, sizeof(fe->fSnap));

    if (layoutOk) {
        const IOReturn fnRc = provider->callPlatformFunction(
            GARNET_DISP_FN_SYMBOL, false, &ops, nullptr, nullptr, nullptr);
        if (fnRc == kIOReturnSuccess) {
            OSNumber *idxNum = OSDynamicCast(OSNumber, provider->getProperty(GARNET_DISP_INDEX_KEY));
            const uint32_t pidx = garnetaccel::fb_provider_index(
                idxNum != nullptr, idxNum ? idxNum->unsigned32BitValue() : 0u);
            opsVerdict = garnetdisp_ops_check_for(ops, pidx);
            if (opsVerdict == GARNET_DOV_OK) {
                snapRc = ops->snapshot(provider, &fe->fSnap);
                if (snapRc == 0) {
                    snapVerdict = garnetaccel::fb_snap_for_index_ops(ops, &fe->fSnap, pidx);
                }
            }
        }
    }

    const garnetaccel::FbStartVerdict verdict = garnetaccel::fb_start_verdict(
        auxOn, mwsBlocks, isNub, layoutOk, opsVerdict, snapRc, snapVerdict);
    if (verdict != garnetaccel::kFbStartOk) {
        bzero(&fe->fSnap, sizeof(fe->fSnap));
        if (ops && ops->trace) {
            ops->trace(GARNET_DTR_START_REFUSED, static_cast<uint64_t>(verdict),
                       static_cast<uint64_t>(snapVerdict));
        }
        return false;
    }

    fe->fOps = ops;
    fe->fNub = provider;
    fe->fPowerState = 2u;
    fe->fConnPower = 1u;

    using BaseStartFn = bool (*)(void *, IOService *);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbStart);
    const bool started = base ? reinterpret_cast<BaseStartFn>(base)(self, provider) : false;
    if (started && fe->fOps && fe->fOps->trace) {
        fe->fOps->trace(GARNET_DTR_START_OK, reinterpret_cast<uintptr_t>(self), fe->fSnap.index);
    }
    return started;
}

IOReturn late_fb_enable_controller(void *self) {
    LateFbExtra *fe = fb_extra(self);
    if (late_aux_killed() || !fe->fOps) return kIOReturnUnsupported;
    late_fb_init_pm(reinterpret_cast<IOService *>(self));
    if (fe->fOps->trace) {
        fe->fOps->trace(GARNET_DTR_ENABLE, reinterpret_cast<uintptr_t>(self), fe->fSnap.index);
    }
    return kIOReturnSuccess;
}

IODeviceMemory *late_fb_get_aperture(void *self, IOPixelAperture aperture) {
    garnetaccel::FbAperture ap {};
    if (late_aux_killed() || !garnetaccel::fb_aperture(&fb_extra(self)->fSnap, aperture, &ap)) {
        return nullptr;
    }
    return IODeviceMemory::withRange(ap.phys, ap.len);
}

IODeviceMemory *late_fb_get_vram(void *self) {
    return late_fb_get_aperture(self, kIOFBSystemAperture);
}

const char *late_fb_get_pixel_formats(void *) {
    static const char kFormats[] = IO32BitDirectPixels "\0";
    return kFormats;
}

IOItemCount late_fb_get_mode_count(void *) {
    return garnetaccel::fb_mode_count();
}

IOReturn late_fb_get_modes(void *, IODisplayModeID *allDisplayModes) {
    if (!allDisplayModes) return kIOReturnBadArgument;
    allDisplayModes[0] = static_cast<IODisplayModeID>(garnetaccel::kFbModeId);
    return kIOReturnSuccess;
}

IOReturn late_fb_get_mode_info(void *self, IODisplayModeID displayMode,
                               IODisplayModeInformation *info) {
    garnetaccel::FbModeInfo mi {};
    if (!info || !garnetaccel::fb_mode_info(&fb_extra(self)->fSnap, displayMode, &mi)) {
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

UInt64 late_fb_get_pixel_fmts_for_mode(void *, IODisplayModeID, IOIndex) {
    return 0u;
}

IOReturn late_fb_get_pixel_info(void *self, IODisplayModeID displayMode, IOIndex depth,
                                IOPixelAperture aperture, IOPixelInformation *pixelInfo) {
    garnetaccel::FbPixelInfo pi {};
    if (!pixelInfo || !garnetaccel::fb_pixel_info(&fb_extra(self)->fSnap, displayMode, depth, aperture, &pi)) {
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

IOReturn late_fb_get_cur_mode(void *, IODisplayModeID *displayMode, IOIndex *depth) {
    if (displayMode) *displayMode = static_cast<IODisplayModeID>(garnetaccel::kFbModeId);
    if (depth) *depth = 0;
    return kIOReturnSuccess;
}

IOReturn late_fb_set_mode(void *self, IODisplayModeID displayMode, IOIndex depth) {
    LateFbExtra *fe = fb_extra(self);
    if (fe->fOps && fe->fOps->trace) {
        fe->fOps->trace(GARNET_DTR_SETMODE, static_cast<uint64_t>(displayMode),
                        static_cast<uint64_t>(depth));
    }
    return garnetaccel::fb_mode_ok(displayMode, depth) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn late_fb_get_startup_mode(void *self, IODisplayModeID *displayMode, IOIndex *depth) {
    return late_fb_get_cur_mode(self, displayMode, depth);
}

IOReturn late_fb_set_attr(void *self, IOSelect attribute, uintptr_t value) {
    LateFbExtra *fe = fb_extra(self);
    if (garnetaccel::fb_power_attr(attribute)) {
        const uint32_t next = static_cast<uint32_t>(value);
        if (next < 2u && gLate.fbHandleEventFn) {
            (void)gLate.fbHandleEventFn(self, kIOFBNotifyWillPowerOff, nullptr);
        }
        fe->fPowerState = next;
        const uint32_t eff = garnetaccel::fb_effective_power(fe->fPowerState, fe->fConnPower);
        if (fe->fOps && fe->fOps->power) (void)fe->fOps->power(fe->fNub, eff);
        if (fe->fOps && fe->fOps->trace) fe->fOps->trace(GARNET_DTR_POWER, eff, fe->fSnap.index);
        if (next >= 2u && gLate.fbHandleEventFn) {
            (void)gLate.fbHandleEventFn(self, kIOFBNotifyDidPowerOn, nullptr);
        }
        return kIOReturnSuccess;
    }
    using BaseFn = IOReturn (*)(void *, IOSelect, uintptr_t);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbSetAttr);
    return base ? reinterpret_cast<BaseFn>(base)(self, attribute, value) : kIOReturnUnsupported;
}

IOReturn late_fb_get_attr(void *self, IOSelect attribute, uintptr_t *value) {
    uint64_t out = 0u;
    const garnetaccel::FbAttrAction act = garnetaccel::fb_attr(attribute, &out);
    if (act == garnetaccel::kFbAttrHandled) {
        if (!value) return kIOReturnBadArgument;
        *value = static_cast<uintptr_t>(out);
        return kIOReturnSuccess;
    }
    if (act == garnetaccel::kFbAttrUnsupported) return kIOReturnUnsupported;
    using BaseFn = IOReturn (*)(void *, IOSelect, uintptr_t *);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbGetAttr);
    return base ? reinterpret_cast<BaseFn>(base)(self, attribute, value) : kIOReturnUnsupported;
}

IOItemCount late_fb_get_conn_count(void *) {
    return 1u;
}

IOReturn late_fb_set_attr_conn(void *self, IOIndex connectIndex, IOSelect attribute, uintptr_t value) {
    LateFbExtra *fe = fb_extra(self);
    if (connectIndex == 0 && garnetaccel::fb_power_attr(attribute)) {
        fe->fConnPower = static_cast<uint32_t>(value);
        const uint32_t eff = garnetaccel::fb_effective_power(fe->fPowerState, fe->fConnPower);
        if (fe->fOps && fe->fOps->power) (void)fe->fOps->power(fe->fNub, eff);
        return kIOReturnSuccess;
    }
    using BaseFn = IOReturn (*)(void *, IOIndex, IOSelect, uintptr_t);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbSetAttrConn);
    return base ? reinterpret_cast<BaseFn>(base)(self, connectIndex, attribute, value) : kIOReturnUnsupported;
}

IOReturn late_fb_get_attr_conn(void *self, IOIndex connectIndex, IOSelect attribute, uintptr_t *value) {
    uint64_t out = 0u;
    const garnetaccel::FbAttrAction act =
        garnetaccel::fb_connection_attr(connectIndex, attribute, fb_extra(self)->fSnap.edidLen, &out);
    if (act == garnetaccel::kFbAttrHandled) {
        if (value && attribute != garnetaccel::kFbAttrHLDDC) {
            *value = static_cast<uintptr_t>(out);
        }
        return kIOReturnSuccess;
    }
    if (act == garnetaccel::kFbAttrUnsupported) return kIOReturnUnsupported;
    using BaseFn = IOReturn (*)(void *, IOIndex, IOSelect, uintptr_t *);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbGetAttrConn);
    return base ? reinterpret_cast<BaseFn>(base)(self, connectIndex, attribute, value) : kIOReturnUnsupported;
}

bool late_fb_has_ddc(void *self, IOIndex connectIndex) {
    return garnetaccel::fb_has_ddc(connectIndex, fb_extra(self)->fSnap.edidLen);
}

IOReturn late_fb_get_ddc_block(void *self, IOIndex connectIndex, UInt32 blockNumber,
                               IOSelect blockType, IOOptionBits,
                               UInt8 *data, IOByteCount *length) {
    if (!data || !length) return kIOReturnBadArgument;
    uint64_t len = static_cast<uint64_t>(*length);
    if (!garnetaccel::fb_ddc_block(&fb_extra(self)->fSnap, connectIndex, blockNumber, blockType, data, &len)) {
        return kIOReturnUnsupported;
    }
    *length = static_cast<IOByteCount>(len);
    return kIOReturnSuccess;
}

// ---- 15-class dynamic slot resolver + override table builder ----

constexpr uint32_t kMaxOverridesPerClass = 32u;

struct OverrideScratch {
    uint16_t  ovrSlots[kAccelClassCount][kMaxOverridesPerClass];
    uintptr_t ovrFns[kAccelClassCount][kMaxOverridesPerClass];
    uint32_t  ovrCounts[kAccelClassCount];
    uint16_t  accPure[17];
    uint16_t  emPure[4];
    uint16_t  dmPure[2];
    uint16_t  mmPure[3];
    uint16_t  vmPure[3];
    uint16_t  resPure[7];
    uint16_t  ctxPure[2];
    uint16_t  subPure[5];
    uint16_t  fbPure[8];
};

bool populate_15_class_overrides(const uint8_t *accNl, uint32_t accNsyms,
                                 const uint8_t *accStr, uint32_t accStrSize,
                                 const uint8_t *gfxNl, uint32_t gfxNsyms,
                                 const uint8_t *gfxStr, uint32_t gfxStrSize,
                                 uint64_t slide,
                                 uintptr_t pureVirtAddr,
                                 const AccelResolvedLayout &resolvedLayout,
                                 ObservedClassBinding bindings[kAccelClassCount],
                                 OverrideScratch *ov,
                                 AccelResolvedSlots &outSlots,
                                 bool allowIoreport = true) {
    bzero(ov, sizeof(*ov));
    outSlots = AccelResolvedSlots {};

    auto discoverClsPure = [&](uint32_t clsIdx, uint16_t *dst, uint32_t expected) -> bool {
        uint32_t got = 0u;
        return discover_pure_virtual_slots(bindings[clsIdx].liveVtWithHdr,
                                           resolvedLayout.classes[clsIdx].nSlots,
                                           pureVirtAddr, dst, expected, got) &&
               got == expected;
    };

    if (!discoverClsPure(kClsAccelerator,    ov->accPure, 17u) ||
        !discoverClsPure(kClsEventMachine,   ov->emPure,   4u) ||
        !discoverClsPure(kClsDisplayMachine, ov->dmPure,   2u) ||
        !discoverClsPure(kClsMemoryMap,      ov->mmPure,   3u) ||
        !discoverClsPure(kClsVidMemory,      ov->vmPure,   3u) ||
        !discoverClsPure(kClsResource,       ov->resPure,  7u) ||
        !discoverClsPure(kCls2DContext,      ov->ctxPure,  2u) ||
        !discoverClsPure(kClsSubmitter,      ov->subPure,  5u) ||
        !discoverClsPure(kClsFramebuffer,    ov->fbPure,   8u)) {
        return false;
    }

    auto resolveSym = [&](uint32_t clsIdx, const char *sym, int32_t fallback, uint16_t &dst) -> bool {
        const bool isAcc = (kAccel15ClassSpecs[clsIdx].owner == kOwnerIOAccel2);
        const uint8_t *nl = isAcc ? accNl : gfxNl;
        const uint32_t ns = isAcc ? accNsyms : gfxNsyms;
        const uint8_t *st = isAcc ? accStr : gfxStr;
        const uint32_t ss = isAcc ? accStrSize : gfxStrSize;
        const uint32_t nslots = resolvedLayout.classes[clsIdx].nSlots;
        return resolve_vtable_slot_checked(
            nl, ns, st, ss, slide, bindings[clsIdx].liveVtWithHdr, nslots,
            sym, resolvedLayout.fromDynamicDiscovery, fallback, dst);
    };

    const int32_t accDelta  = static_cast<int32_t>(resolvedLayout.classes[kClsAccelerator].nSlots) - 350;
    const int32_t cmdqDelta = static_cast<int32_t>(resolvedLayout.classes[kClsCommandQueue].nSlots) - 337;
    const int32_t pipeDelta = static_cast<int32_t>(resolvedLayout.classes[kClsDisplayPipe].nSlots) - 306;

    if (!resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator24freeEv", 18, outSlots.accelFree) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator25startEP9IOService", 184, outSlots.accelStart) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator24stopEP9IOService", 185, outSlots.accelStop) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator213newUserClientEP4taskPvjPP12IOUserClient", 239, outSlots.accelNewUC4) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator219newSharedUserClientEv", 322 + accDelta, outSlots.accelNewSharedUC) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator214newDisplayPipeEv", 329 + accDelta, outSlots.accelNewDisplayPipe) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator213newStatisticsEv", 336 + accDelta, outSlots.accelNewStatistics) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator215newCommandQueueEv", 348 + accDelta, outSlots.accelNewCommandQueue)) {
        return false;
    }
    if (outSlots.accelStart == 0u || outSlots.accelNewUC4 == 0u ||
        outSlots.accelStop != static_cast<uint16_t>(outSlots.accelStart + 1u) ||
        static_cast<uint32_t>(outSlots.accelStop) >= resolvedLayout.classes[kClsAccelerator].nSlots) {
        return false;
    }
    outSlots.accelProbe  = static_cast<uint16_t>(outSlots.accelStart - 1u);
    outSlots.accelNewUC5 = static_cast<uint16_t>(outSlots.accelNewUC4 - 1u);

    if (!resolveSym(kClsEventMachine, "__ZN24IOAccelEventMachineFast24initEP22IOGraphicsAccelerator2ji", 35, outSlots.emInit) ||
        !resolveSym(kClsEventMachine, "__ZN20IOAccelEventMachine219setStampBaseAddressEPVj", 38, outSlots.emSetStampBase) ||
        !resolveSym(kClsEventMachine, "__ZN24IOAccelEventMachineFast212eventTimeoutEi", 68, outSlots.emEventTimeout) ||
        !resolveSym(kClsEventMachine, "__ZN20IOAccelEventMachine220enableStampInterruptEi", 72, outSlots.emEnableStampIrq) ||
        !resolveSym(kClsEventMachine, "__ZN20IOAccelEventMachine221disableStampInterruptEi", 73, outSlots.emDisableStampIrq)) {
        return false;
    }

    uint16_t resGetInfoSlot = 0u;
    if (!resolveSym(kClsMemoryMap, "__ZN16IOAccelMemoryMap4freeEv", 18, outSlots.mmFree) ||
        !resolveSym(kClsVidMemory, "__ZN16IOAccelVidMemory4freeEv", 18, outSlots.vmFree) ||
        !resolveSym(kClsResource, "__ZN16IOAccelResource24freeEv", 18, outSlots.resFree) ||
        !resolveSym(kClsResource, "__ZN16IOAccelResource210initializeEP22IOAccelNewResourceArgsy", 40, outSlots.resInitialize) ||
        !resolveSym(kClsResource, "__ZN16IOAccelResource27prepareEv", 46, outSlots.resPrepare) ||
        !resolveSym(kClsResource, "__ZN16IOAccelResource28completeEv", 47, outSlots.resComplete) ||
        !resolveSym(kClsResource, "__ZN16IOAccelResource215getResourceInfoEP32IOAccelGetResourceInfoReturnDataPj", 53, resGetInfoSlot)) {
        return false;
    }
    // Non-exported pageon (55) and pageoff (57) sit strictly between exported getResourceInfo (53)
    // and pure rebuildPagingBuffer (58 = ov->resPure[0]); fail closed if that 5-slot bracket drifts.
    const uint32_t resNSlots = resolvedLayout.classes[kClsResource].nSlots;
    if (ov->resPure[0] != static_cast<uint16_t>(resGetInfoSlot + 5u) ||
        static_cast<uint32_t>(resGetInfoSlot + 4u) >= resNSlots) {
        return false;
    }
    outSlots.resPageon  = static_cast<uint16_t>(resGetInfoSlot + 2u);
    outSlots.resPageoff = static_cast<uint16_t>(resGetInfoSlot + 4u);

    // externalMethod / clientClose / clientMemoryForType live in IOUserClient's base
    // slot range (never shifted by leaf tail deltas). Resolve each by symbol across
    // IOUserClient subclasses and fail closed on mismatch under dynamic discovery.
    uint16_t shucCloseSlot = 0u;
    uint16_t cmdqCloseSlot = 0u;
    uint16_t ctxMemSlot = 0u;
    if (!resolveSym(kClsSharedUC, "__ZN24IOAccelSharedUserClient214externalMethodEjP25IOExternalMethodArgumentsP24IOExternalMethodDispatchP8OSObjectPv",
                    266, outSlots.sharedUcExtMethod) ||
        !resolveSym(kClsSharedUC, "__ZN24IOAccelSharedUserClient211clientCloseEv",
                    286, shucCloseSlot) ||
        !resolveSym(kClsCommandQueue, "__ZN19IOAccelCommandQueue11clientCloseEv",
                    286, cmdqCloseSlot) ||
        !resolveSym(kCls2DContext, "__ZN15IOAccelContext219clientMemoryForTypeEjPjPP18IOMemoryDescriptor",
                    292, ctxMemSlot) ||
        shucCloseSlot != cmdqCloseSlot) {
        return false;
    }

    outSlots.cmdqGetOwningTask   = ov->subPure[0];
    outSlots.cmdqGetGPUTask      = ov->subPure[1];
    outSlots.cmdqGetOwningTaskPid = ov->subPure[2];
    outSlots.cmdqAffectedByReset = ov->subPure[3];
    outSlots.cmdqShouldNoop      = ov->subPure[4];
    const uint32_t cmdqNSlots = resolvedLayout.classes[kClsCommandQueue].nSlots;
    if (cmdqNSlots < 32u ||
        !resolveSym(kClsCommandQueue, "__ZN19IOAccelCommandQueue17commandQueueStartEv", 316 + cmdqDelta, outSlots.cmdqStart) ||
        !resolveSym(kClsCommandQueue, "__ZN19IOAccelCommandQueue27processSegmentKernelCommandEP26IOAccelSegmentResourceListPK20IOAccelKernelCommandS4_",
                    321 + cmdqDelta, outSlots.cmdqProcSegCmd) ||
        !resolveSym(kClsCommandQueue, "__ZN19IOAccelCommandQueue16parseSegmentListEP14IOAccelShared2PK32IOAccelSegmentResourceListHeaderP18IOAccelDeviceShmem",
                    326 + cmdqDelta, outSlots.cmdqParseSegList) ||
        !resolveSym(kClsCommandQueue, "__ZN19IOAccelCommandQueue22canSubmitCommandBufferEv",
                    335 + cmdqDelta, outSlots.cmdqCanSubmit) ||
        !resolveSym(kClsCommandQueue, "__ZN19IOAccelCommandQueue24pauseSubmitCommandBufferEv",
                    336 + cmdqDelta, outSlots.cmdqPauseSubmit)) {
        return false;
    }

    if (!resolveSym(kClsDisplayPipe, "__ZN18IOAccelDisplayPipe23initFramebufferResourceEjP16IOAccelResource2", 267 + pipeDelta, outSlots.pipeInitFbRes) ||
        !resolveSym(kClsDisplayPipe, "__ZN18IOAccelDisplayPipe18performTransactionEP30IOAccelDisplayPipeTransaction2", 277 + pipeDelta, outSlots.pipePerformTxn) ||
        !resolveSym(kClsDisplayPipe, "__ZN18IOAccelDisplayPipe21isTransactionCompleteEP30IOAccelDisplayPipeTransaction2", 278 + pipeDelta, outSlots.pipeIsTxnComplete) ||
        !resolveSym(kClsDisplayPipe, "__ZN18IOAccelDisplayPipe17submitTransactionEP30IOAccelDisplayPipeTransaction2", 279 + pipeDelta, outSlots.pipeSubmitTxn)) {
        return false;
    }

    if (!resolveSym(kClsStatistics, "__ZN18IOAccelStatistics221writePerformanceStatsEP12OSDictionaryb", 36, outSlots.statsWritePerf)) {
        return false;
    }
    // Optional IOReport overrides (slots 39/40/41): skip cleanly if disabled or absent.
    const bool iorepSlotsOk = allowIoreport &&
        resolveSym(kClsStatistics, "__ZN18IOAccelStatistics213setupChannelsEv", 39, outSlots.statsSetupChannels) &&
        resolveSym(kClsStatistics, "__ZN18IOAccelStatistics215configureReportEP19IOReportChannelListjPvS2_", 40, outSlots.statsConfigureReport) &&
        resolveSym(kClsStatistics, "__ZN18IOAccelStatistics212updateReportEP19IOReportChannelListjPvS2_", 41, outSlots.statsUpdateReport);
    outSlots.ioreportAvailable = iorepSlotsOk;
    if (!iorepSlotsOk) {
        outSlots.statsSetupChannels   = 0u;
        outSlots.statsConfigureReport = 0u;
        outSlots.statsUpdateReport    = 0u;
    }

    outSlots.subFree = outSlots.accelFree;
    if (!resolveSym(kClsSubmitter, "__ZN17IOAccelSubmitter25startEP9IOService", 184, outSlots.subStart) ||
        !resolveSym(kClsSubmitter, "__ZN17IOAccelSubmitter24stopEP9IOService", 185, outSlots.subStop)) {
        return false;
    }
    const uint32_t subNSlots = resolvedLayout.classes[kClsSubmitter].nSlots;
    const int32_t subSerCand = static_cast<int32_t>(outSlots.subStart) - 89;
    if (outSlots.subStart != outSlots.accelStart || outSlots.subStop != outSlots.accelStop ||
        subSerCand < 0 ||
        static_cast<uint32_t>(outSlots.accelProbe) >= subNSlots ||
        static_cast<uint32_t>(subSerCand) >= subNSlots ||
        static_cast<uint32_t>(outSlots.sharedUcExtMethod) >= subNSlots ||
        static_cast<uint32_t>(shucCloseSlot) >= subNSlots ||
        static_cast<uint32_t>(ctxMemSlot) >= subNSlots ||
        bindings[kClsAccelerator].liveVtWithHdr[kVtableHeaderPtrs + outSlots.accelProbe] !=
            bindings[kClsSubmitter].liveVtWithHdr[kVtableHeaderPtrs + outSlots.accelProbe] ||
        bindings[kClsAccelerator].liveVtWithHdr[kVtableHeaderPtrs + static_cast<uint32_t>(subSerCand)] !=
            bindings[kClsSubmitter].liveVtWithHdr[kVtableHeaderPtrs + static_cast<uint32_t>(subSerCand)]) {
        return false;
    }
    outSlots.subSerializeProps   = static_cast<uint16_t>(subSerCand);
    outSlots.subExtMethod        = outSlots.sharedUcExtMethod;
    outSlots.subClientClose      = shucCloseSlot;
    outSlots.subClientMemForType = ctxMemSlot;

    if (!resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer5startEP9IOService", 184, outSlots.fbStart) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer12getVRAMRangeEv", static_cast<int32_t>(ov->fbPure[0]) + 1, outSlots.fbGetVRAMRange) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer16enableControllerEv", static_cast<int32_t>(ov->fbPure[0]) + 2, outSlots.fbEnableController) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer14setDisplayModeEii", static_cast<int32_t>(ov->fbPure[7]) + 1, outSlots.fbSetDisplayMode) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer21getStartupDisplayModeEPiS0_", static_cast<int32_t>(ov->fbPure[7]) + 4, outSlots.fbGetStartupMode) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer12setAttributeEjm", static_cast<int32_t>(ov->fbPure[7]) + 7, outSlots.fbSetAttr) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer12getAttributeEjPm", static_cast<int32_t>(ov->fbPure[7]) + 8, outSlots.fbGetAttr) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer18getConnectionCountEv", static_cast<int32_t>(ov->fbPure[7]) + 12, outSlots.fbGetConnCount) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer25setAttributeForConnectionEijm", static_cast<int32_t>(ov->fbPure[7]) + 13, outSlots.fbSetAttrConn) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer25getAttributeForConnectionEijPm", static_cast<int32_t>(ov->fbPure[7]) + 14, outSlots.fbGetAttrConn) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer13hasDDCConnectEi", static_cast<int32_t>(ov->fbPure[7]) + 26, outSlots.fbHasDDC) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer11getDDCBlockEijjjPhPy", static_cast<int32_t>(ov->fbPure[7]) + 27, outSlots.fbGetDDCBlock)) {
        return false;
    }

    auto add = [&](uint32_t c, uint16_t slot, auto fnPtr) -> bool {
        const uint32_t k = ov->ovrCounts[c];
        if (k >= kMaxOverridesPerClass) return false;
        ov->ovrSlots[c][k] = slot;
        ov->ovrFns[c][k] = reinterpret_cast<uintptr_t>(fnPtr);
        ov->ovrCounts[c] = k + 1u;
        return true;
    };

#define GARNET_ADD_OSDEFINE(C) \
    if (!add((C), 0u, &late_cls_d1<(C)>) || \
        !add((C), 1u, &late_cls_d0<(C)>) || \
        !add((C), 7u, &late_cls_get_metaclass<(C)>)) return false

    GARNET_ADD_OSDEFINE(0u);
    GARNET_ADD_OSDEFINE(1u);
    GARNET_ADD_OSDEFINE(2u);
    GARNET_ADD_OSDEFINE(3u);
    GARNET_ADD_OSDEFINE(4u);
    GARNET_ADD_OSDEFINE(5u);
    GARNET_ADD_OSDEFINE(6u);
    GARNET_ADD_OSDEFINE(7u);
    GARNET_ADD_OSDEFINE(8u);
    GARNET_ADD_OSDEFINE(9u);
    GARNET_ADD_OSDEFINE(10u);
    GARNET_ADD_OSDEFINE(11u);
    GARNET_ADD_OSDEFINE(12u);
    GARNET_ADD_OSDEFINE(13u);
    GARNET_ADD_OSDEFINE(14u);
#undef GARNET_ADD_OSDEFINE

    // [0] GarnetAccelerator (26 method overrides + 3 OSDefine = 29)
    if (!add(kClsAccelerator, outSlots.accelFree,           &late_accel_free) ||
        !add(kClsAccelerator, outSlots.accelProbe,          &late_accel_probe) ||
        !add(kClsAccelerator, outSlots.accelStart,          &late_accel_start) ||
        !add(kClsAccelerator, outSlots.accelNewUC5,         &late_accel_new_uc5) ||
        !add(kClsAccelerator, outSlots.accelNewUC4,         &late_accel_new_uc4) ||
        !add(kClsAccelerator, ov->accPure[0],               &late_accel_stamp_mem) ||
        !add(kClsAccelerator, ov->accPure[1],               &late_accel_new_em) ||
        !add(kClsAccelerator, ov->accPure[2],               &late_accel_new_user_task) ||
        !add(kClsAccelerator, ov->accPure[3],               &late_accel_populate_cfg) ||
        !add(kClsAccelerator, ov->accPure[4],               &late_accel_configure) ||
        !add(kClsAccelerator, ov->accPure[5],               &late_accel_teardown) ||
        !add(kClsAccelerator, ov->accPure[6],               &late_accel_new_kern_task) ||
        !add(kClsAccelerator, ov->accPure[7],               &late_accel_new_disp_machine) ||
        !add(kClsAccelerator, outSlots.accelNewSharedUC,    &late_accel_new_shared_uc) ||
        !add(kClsAccelerator, ov->accPure[8],               &late_accel_new_gl_ctx) ||
        !add(kClsAccelerator, ov->accPure[9],               &late_accel_new_cl_ctx) ||
        !add(kClsAccelerator, ov->accPure[10],              &late_accel_new_surface) ||
        !add(kClsAccelerator, ov->accPure[11],              &late_accel_new_2d_ctx) ||
        !add(kClsAccelerator, ov->accPure[12],              &late_accel_new_video_ctx) ||
        !add(kClsAccelerator, outSlots.accelNewDisplayPipe, &late_accel_new_disp_pipe) ||
        !add(kClsAccelerator, ov->accPure[13],              &late_accel_new_sys_mem) ||
        !add(kClsAccelerator, ov->accPure[14],              &late_accel_new_vid_mem) ||
        !add(kClsAccelerator, ov->accPure[15],              &late_accel_new_resource) ||
        !add(kClsAccelerator, outSlots.accelNewStatistics,  &late_accel_new_statistics) ||
        !add(kClsAccelerator, ov->accPure[16],              &late_accel_new_mem_map) ||
        !add(kClsAccelerator, outSlots.accelNewCommandQueue,&late_accel_new_cmd_queue)) {
        return false;
    }

    // [1] GarnetEventMachine
    if (!add(kClsEventMachine, outSlots.emInit,            &late_em_init) ||
        !add(kClsEventMachine, outSlots.emEventTimeout,    &late_em_event_timeout) ||
        !add(kClsEventMachine, outSlots.emEnableStampIrq,  &late_em_enable_irq) ||
        !add(kClsEventMachine, outSlots.emDisableStampIrq, &late_em_disable_irq) ||
        !add(kClsEventMachine, ov->emPure[0],              &late_em_write_stamp) ||
        !add(kClsEventMachine, ov->emPure[1],              &late_em_prepare_barrier) ||
        !add(kClsEventMachine, ov->emPure[2],              &late_em_complete_barrier) ||
        !add(kClsEventMachine, ov->emPure[3],              &late_em_write_barrier_elem)) {
        return false;
    }

    // [3] GarnetDisplayMachine
    if (!add(kClsDisplayMachine, ov->dmPure[0], &late_dm_will_change) ||
        !add(kClsDisplayMachine, ov->dmPure[1], &late_dm_did_change)) {
        return false;
    }

    // [5] GarnetMemoryMap
    if (!add(kClsMemoryMap, outSlots.mmFree, &late_mm_free) ||
        !add(kClsMemoryMap, ov->mmPure[0], &late_mm_commit) ||
        !add(kClsMemoryMap, ov->mmPure[1], &late_mm_release) ||
        !add(kClsMemoryMap, ov->mmPure[2], &late_mm_update)) {
        return false;
    }

    // [6] GarnetVidMemory
    if (!add(kClsVidMemory, outSlots.vmFree, &late_vidmem_free) ||
        !add(kClsVidMemory, ov->vmPure[0], &late_vidmem_phys_seg) ||
        !add(kClsVidMemory, ov->vmPure[1], &late_vidmem_alloc) ||
        !add(kClsVidMemory, ov->vmPure[2], &late_vidmem_dealloc)) {
        return false;
    }

    // [7] GarnetResource
    if (!add(kClsResource, outSlots.resFree,       &late_res_free) ||
        !add(kClsResource, outSlots.resInitialize, &late_res_initialize) ||
        !add(kClsResource, outSlots.resPrepare,    &late_res_prepare) ||
        !add(kClsResource, outSlots.resComplete,   &late_res_complete) ||
        !add(kClsResource, outSlots.resPageon,     &late_res_pageon) ||
        !add(kClsResource, outSlots.resPageoff,    &late_res_pageoff) ||
        !add(kClsResource, ov->resPure[0], &late_res_rebuild_paging) ||
        !add(kClsResource, ov->resPure[1], &late_res_level_off) ||
        !add(kClsResource, ov->resPure[2], &late_res_backing_off) ||
        !add(kClsResource, ov->resPure[3], &late_res_calc_iosurf_vram) ||
        !add(kClsResource, ov->resPure[4], &late_res_add_aper) ||
        !add(kClsResource, ov->resPure[5], &late_res_rem_aper) ||
        !add(kClsResource, ov->resPure[6], &late_res_aper_md)) {
        return false;
    }

    // [8] Garnet2DContext
    if (!add(kCls2DContext, ov->ctxPure[0], &late_ctx2d_blit_copy) ||
        !add(kCls2DContext, ov->ctxPure[1], &late_ctx2d_blit_fill)) {
        return false;
    }

    // [9] GarnetSharedUserClient
    if (!add(kClsSharedUC, outSlots.sharedUcExtMethod, &late_shareduc_ext_method)) {
        return false;
    }

    // [10] GarnetCommandQueue
    if (!add(kClsCommandQueue, outSlots.cmdqGetOwningTask,    &late_cmdq_tramp0<300u, &AccelResolvedSlots::cmdqGetOwningTask>) ||
        !add(kClsCommandQueue, outSlots.cmdqGetGPUTask,       &late_cmdq_tramp0<301u, &AccelResolvedSlots::cmdqGetGPUTask>) ||
        !add(kClsCommandQueue, outSlots.cmdqGetOwningTaskPid, &late_cmdq_tramp0<302u, &AccelResolvedSlots::cmdqGetOwningTaskPid>) ||
        !add(kClsCommandQueue, outSlots.cmdqAffectedByReset,  &late_cmdq_affected_by_reset) ||
        !add(kClsCommandQueue, outSlots.cmdqShouldNoop,       &late_cmdq_tramp0<305u, &AccelResolvedSlots::cmdqShouldNoop>) ||
        !add(kClsCommandQueue, outSlots.cmdqStart,            &late_cmdq_tramp0<316u, &AccelResolvedSlots::cmdqStart>) ||
        !add(kClsCommandQueue, outSlots.cmdqProcSegCmd,       &late_cmdq_tramp3p<321u, &AccelResolvedSlots::cmdqProcSegCmd>) ||
        !add(kClsCommandQueue, outSlots.cmdqParseSegList,     &late_cmdq_tramp3p<326u, &AccelResolvedSlots::cmdqParseSegList>) ||
        !add(kClsCommandQueue, outSlots.cmdqCanSubmit,        &late_cmdq_tramp0<335u, &AccelResolvedSlots::cmdqCanSubmit>) ||
        !add(kClsCommandQueue, outSlots.cmdqPauseSubmit,      &late_cmdq_tramp0<336u, &AccelResolvedSlots::cmdqPauseSubmit>)) {
        return false;
    }

    // [11] GarnetDisplayPipe
    if (!add(kClsDisplayPipe, outSlots.pipeInitFbRes,     &late_pipe_init_fb_res) ||
        !add(kClsDisplayPipe, outSlots.pipePerformTxn,    &late_pipe_perform_txn) ||
        !add(kClsDisplayPipe, outSlots.pipeIsTxnComplete, &late_pipe_is_txn_complete) ||
        !add(kClsDisplayPipe, outSlots.pipeSubmitTxn,     &late_pipe_submit_txn)) {
        return false;
    }

    // [12] GarnetStatistics (PerformanceStatistics required; IOReport channels optional)
    if (!add(kClsStatistics, outSlots.statsWritePerf, &late_stats_write_perf)) {
        return false;
    }
    if (outSlots.ioreportAvailable) {
        if (!add(kClsStatistics, outSlots.statsSetupChannels,   &late_stats_setup_channels) ||
            !add(kClsStatistics, outSlots.statsConfigureReport, &late_stats_configure_report) ||
            !add(kClsStatistics, outSlots.statsUpdateReport,    &late_stats_update_report)) {
            return false;
        }
    }

    // [13] IOAccelGarnetSubmitter
    if (!add(kClsSubmitter, outSlots.subFree,             &late_sub_free) ||
        !add(kClsSubmitter, outSlots.subSerializeProps,   &late_sub_serialize_props) ||
        !add(kClsSubmitter, outSlots.subStart,            &late_sub_start) ||
        !add(kClsSubmitter, outSlots.subStop,             &late_sub_stop) ||
        !add(kClsSubmitter, outSlots.subExtMethod,        &late_sub_external_method) ||
        !add(kClsSubmitter, outSlots.subClientClose,      &late_sub_client_close) ||
        !add(kClsSubmitter, outSlots.subClientMemForType, &late_sub_client_mem) ||
        !add(kClsSubmitter, ov->subPure[0],               &late_sub_get_owning_task) ||
        !add(kClsSubmitter, ov->subPure[1],               &late_sub_get_gpu_task) ||
        !add(kClsSubmitter, ov->subPure[2],               &late_sub_get_owning_pid) ||
        !add(kClsSubmitter, ov->subPure[3],               &late_sub_affected_by_reset) ||
        !add(kClsSubmitter, ov->subPure[4],               &late_sub_should_noop)) {
        return false;
    }

    // [14] GarnetFramebuffer
    if (!add(kClsFramebuffer, outSlots.fbStart,            &late_fb_start) ||
        !add(kClsFramebuffer, ov->fbPure[0],               &late_fb_get_aperture) ||
        !add(kClsFramebuffer, outSlots.fbGetVRAMRange,     &late_fb_get_vram) ||
        !add(kClsFramebuffer, outSlots.fbEnableController, &late_fb_enable_controller) ||
        !add(kClsFramebuffer, ov->fbPure[1],               &late_fb_get_pixel_formats) ||
        !add(kClsFramebuffer, ov->fbPure[2],               &late_fb_get_mode_count) ||
        !add(kClsFramebuffer, ov->fbPure[3],               &late_fb_get_modes) ||
        !add(kClsFramebuffer, ov->fbPure[4],               &late_fb_get_mode_info) ||
        !add(kClsFramebuffer, ov->fbPure[5],               &late_fb_get_pixel_fmts_for_mode) ||
        !add(kClsFramebuffer, ov->fbPure[6],               &late_fb_get_pixel_info) ||
        !add(kClsFramebuffer, ov->fbPure[7],               &late_fb_get_cur_mode) ||
        !add(kClsFramebuffer, outSlots.fbSetDisplayMode,   &late_fb_set_mode) ||
        !add(kClsFramebuffer, outSlots.fbGetStartupMode,   &late_fb_get_startup_mode) ||
        !add(kClsFramebuffer, outSlots.fbSetAttr,          &late_fb_set_attr) ||
        !add(kClsFramebuffer, outSlots.fbGetAttr,          &late_fb_get_attr) ||
        !add(kClsFramebuffer, outSlots.fbGetConnCount,     &late_fb_get_conn_count) ||
        !add(kClsFramebuffer, outSlots.fbSetAttrConn,      &late_fb_set_attr_conn) ||
        !add(kClsFramebuffer, outSlots.fbGetAttrConn,      &late_fb_get_attr_conn) ||
        !add(kClsFramebuffer, outSlots.fbHasDDC,           &late_fb_has_ddc) ||
        !add(kClsFramebuffer, outSlots.fbGetDDCBlock,      &late_fb_get_ddc_block)) {
        return false;
    }

    for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
        bindings[c].overrideSlots = ov->ovrSlots[c];
        bindings[c].overrideFns   = ov->ovrFns[c];
        bindings[c].numOverrides  = ov->ovrCounts[c];
    }
    return true;
}
