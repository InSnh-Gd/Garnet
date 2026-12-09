//
//  syskc_latebind_pure.h — SystemKernelExtensions.kc MH_FILESET parser,
//  dual-anchor KASLR slide / live LC_UUID proof, dynamic symbol-to-slot vtable
//  resolver with multi-build layout fallback, and runtime vtable synthesizer.
//
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace garnet_latebind {

// x86_64 XNU kernel + SystemKC kext map starts at 0xFFFFFF7F00000000 (SysKC at 0xFFFFFF7F..., BootKC at 0xFFFFFF80...).
constexpr uint64_t kKernelCanonicalMin = 0xFFFFFF7F00000000ULL;
constexpr uint64_t kPageMask           = 0xFFFULL;
constexpr uint64_t kMaxSysKCFileBytes  = 512ULL * 1024ULL * 1024ULL;
constexpr uint32_t kMaxSymtabEntries   = 2000000u;
constexpr uint32_t kMaxStrtabBytes     = 32u * 1024u * 1024u;
constexpr uint32_t kMaxVtableSlots     = 512u;
constexpr uint32_t kVtableHeaderPtrs   = 2u;   // Itanium ABI offset-to-top + RTTI
constexpr uint32_t kIOFramebufferMinClassSize = 0x180u;
constexpr uint32_t kIOFramebufferMaxClassSize = 2048u;
constexpr uint32_t kIOFramebufferMinSlots     = 300u;

constexpr uint32_t kMachMagic64        = 0xFEEDFACFu;
constexpr uint32_t kCpuTypeX86_64      = 0x01000007u;
constexpr uint32_t kFileTypeFileset    = 12u;
constexpr uint32_t kFileTypeKextBundle = 11u;

constexpr uint32_t kLcSymtab           = 0x00000002u;
constexpr uint32_t kLcSegment64        = 0x00000019u;
constexpr uint32_t kLcUuid             = 0x0000001Bu;
constexpr uint32_t kLcFilesetEntry     = 0x80000035u;

constexpr char kSysKCPath[]            = "/System/Library/KernelCollections/SystemKernelExtensions.kc";
constexpr char kIOGraphicsBundleID[]   = "com.apple.iokit.IOGraphicsFamily";
constexpr char kIOAccel2BundleID[]     = "com.apple.iokit.IOAcceleratorFamily2";

// Reference baseline constants (used by verified fallback entries & legacy unit tests).
constexpr uint32_t kIOFramebufferClassSize = 464u;
constexpr uint32_t kIOFramebufferNSlots    = 350u;

// Mangled C++ ABI symbols required from IOGraphicsFamily for late-bound primary framebuffer & DDC.
constexpr char kSymIOFramebufferMeta[]              = "__ZN13IOFramebuffer10gMetaClassE";
constexpr char kSymIOFramebufferVtable[]            = "__ZTV13IOFramebuffer";
constexpr char kSymIOFramebufferC2[]                = "__ZN13IOFramebufferC2EPK11OSMetaClass";
constexpr char kSymIOFramebufferD2[]                = "__ZN13IOFramebufferD2Ev";
constexpr char kSymIOFramebufferHandleEvent[]       = "__ZN13IOFramebuffer11handleEventEiPv";
constexpr char kSymIOFramebufferD1[]                = "__ZN13IOFramebufferD1Ev";
constexpr char kSymIOFramebufferD0[]                = "__ZN13IOFramebufferD0Ev";
constexpr char kSymIOFramebufferGetMetaClass[]      = "__ZNK13IOFramebuffer12getMetaClassEv";
constexpr char kSymIOFramebufferFree[]              = "__ZN13IOFramebuffer4freeEv";
constexpr char kSymIOFramebufferSetProperties[]     = "__ZN13IOFramebuffer13setPropertiesEP8OSObject";
constexpr char kSymIOFramebufferProbe[]             = "__ZN13IOFramebuffer5probeEP9IOServicePi";
constexpr char kSymIOFramebufferStart[]             = "__ZN13IOFramebuffer5startEP9IOService";
constexpr char kSymIOFramebufferStop[]              = "__ZN13IOFramebuffer4stopEP9IOService";
constexpr char kSymIOFramebufferMessage[]           = "__ZN13IOFramebuffer7messageEjP9IOServicePv";
constexpr char kSymIOFramebufferDoI2CRequest[]      = "__ZN13IOFramebuffer12doI2CRequestEjP14IOI2CBusTimingP12IOI2CRequest";
constexpr char kSymIOFramebufferSetGammaTable5[]    = "__ZN13IOFramebuffer13setGammaTableEjjjPvb";
constexpr char kSymIOFramebufferIsConsoleDevice[]   = "__ZN13IOFramebuffer15isConsoleDeviceEv";
constexpr char kSymIOFramebufferGetVRAMRange[]      = "__ZN13IOFramebuffer12getVRAMRangeEv";
constexpr char kSymIOFramebufferEnableController[]  = "__ZN13IOFramebuffer16enableControllerEv";
constexpr char kSymIOFramebufferSetDisplayMode[]    = "__ZN13IOFramebuffer14setDisplayModeEii";
constexpr char kSymIOFramebufferGetStartupMode[]    = "__ZN13IOFramebuffer21getStartupDisplayModeEPiS0_";
constexpr char kSymIOFramebufferSetCLUT[]           = "__ZN13IOFramebuffer18setCLUTWithEntriesEP12IOColorEntryjjj";
constexpr char kSymIOFramebufferSetGammaTable4[]    = "__ZN13IOFramebuffer13setGammaTableEjjjPv";
constexpr char kSymIOFramebufferSetAttribute[]      = "__ZN13IOFramebuffer12setAttributeEjm";
constexpr char kSymIOFramebufferGetAttribute[]      = "__ZN13IOFramebuffer12getAttributeEjPm";
constexpr char kSymIOFramebufferGetTimingInfo[]     = "__ZN13IOFramebuffer27getTimingInfoForDisplayModeEiP19IOTimingInformation";
constexpr char kSymIOFramebufferValidateTiming[]    = "__ZN13IOFramebuffer22validateDetailedTimingEPvy";
constexpr char kSymIOFramebufferSetDetailedTimings[]= "__ZN13IOFramebuffer18setDetailedTimingsEP7OSArray";
constexpr char kSymIOFramebufferGetConnectionCount[]= "__ZN13IOFramebuffer18getConnectionCountEv";
constexpr char kSymIOFramebufferSetAttrForConn[]    = "__ZN13IOFramebuffer25setAttributeForConnectionEijm";
constexpr char kSymIOFramebufferGetAttrForConn[]    = "__ZN13IOFramebuffer25getAttributeForConnectionEijPm";
constexpr char kSymIOFramebufferConvertCursor[]       = "__ZN13IOFramebuffer18convertCursorImageEPvP26IOHardwareCursorDescriptorP20IOHardwareCursorInfo";
constexpr char kSymIOFramebufferSetCursorImage[]    = "__ZN13IOFramebuffer14setCursorImageEPv";
constexpr char kSymIOFramebufferSetCursorState[]    = "__ZN13IOFramebuffer14setCursorStateEiib";
constexpr char kSymIOFramebufferHasDDCConnect[]     = "__ZN13IOFramebuffer13hasDDCConnectEi";
constexpr char kSymIOFramebufferGetDDCBlock[]       = "__ZN13IOFramebuffer11getDDCBlockEijjjPhPy";
constexpr char kSymIOFramebufferRegisterInterrupt[] = "__ZN13IOFramebuffer24registerForInterruptTypeEjPFvP8OSObjectPvES1_S2_PS2_";
constexpr char kSymIOFramebufferUnregisterInterrupt[]= "__ZN13IOFramebuffer19unregisterInterruptEPv";
constexpr char kSymIOFramebufferSetInterruptState[] = "__ZN13IOFramebuffer17setInterruptStateEPvj";

// Mangled C++ ABI symbols for late-bound GarnetI2CInterface (IOI2CInterface).
constexpr char kSymIOI2CInterfaceMeta[]             = "__ZN14IOI2CInterface10gMetaClassE";
constexpr char kSymIOI2CInterfaceVtable[]           = "__ZTV14IOI2CInterface";
constexpr char kSymIOI2CInterfaceC2[]               = "__ZN14IOI2CInterfaceC2EPK11OSMetaClass";
constexpr char kSymIOI2CInterfaceD2[]               = "__ZN14IOI2CInterfaceD2Ev";
constexpr char kSymIOI2CInterfaceRegisterI2C[]      = "__ZN14IOI2CInterface11registerI2CEy";

// Mangled C++ ABI symbols for late-bound GarnetDisplayParameterHandler (IODisplayParameterHandler)
// and IODisplay parameter helpers / registry keys.
constexpr char kSymIODisplayParamHandlerMeta[]      = "__ZN25IODisplayParameterHandler10gMetaClassE";
constexpr char kSymIODisplayParamHandlerVtable[]    = "__ZTV25IODisplayParameterHandler";
constexpr char kSymIODisplayParamHandlerC2[]        = "__ZN25IODisplayParameterHandlerC2EPK11OSMetaClass";
constexpr char kSymIODisplayParamHandlerD2[]        = "__ZN25IODisplayParameterHandlerD2Ev";
constexpr char kSymIODisplayAddParameter[]          = "__ZN9IODisplay12addParameterEP12OSDictionaryPK8OSSymbolii";
constexpr char kSymIODisplaySetParameter[]          = "__ZN9IODisplay12setParameterEP12OSDictionaryPK8OSSymboli";
constexpr char kSymIODisplayParametersKey[]         = "_gIODisplayParametersKey";
constexpr char kSymIODisplayBrightnessKey[]         = "_gIODisplayBrightnessKey";
constexpr char kSymIODisplayContrastKey[]           = "_gIODisplayContrastKey";
constexpr char kSymIODisplaySpeakerVolumeKey[]      = "_gIODisplaySpeakerVolumeKey";
constexpr char kSymIODisplayAudioMuteKey[]          = "_gIODisplayAudioMuteAndScreenBlankKey";
constexpr char kSymIODisplayParametersCommitKey[]   = "_gIODisplayParametersCommitKey";
constexpr char kSymIODisplayCapabilityStringKey[]   = "_gIODisplayCapabilityStringKey";

// Anchor symbol from IOAcceleratorFamily2 for dual-anchor KASLR slide proof.
constexpr char kSymIOGraphicsAccel2Meta[]           = "__ZN22IOGraphicsAccelerator210gMetaClassE";

// Verified baseline slot indices for macOS 26.x fallback table (25G83 / 25G332).
constexpr uint16_t kPrimaryFbSlotD1                   = 0u;
constexpr uint16_t kPrimaryFbSlotD0                   = 1u;
constexpr uint16_t kPrimaryFbSlotGetMetaClass         = 7u;
constexpr uint16_t kPrimaryFbSlotFree                 = 18u;
constexpr uint16_t kPrimaryFbSlotSetProperties        = 96u;
constexpr uint16_t kPrimaryFbSlotProbe                = 183u;
constexpr uint16_t kPrimaryFbSlotStart                = 184u;
constexpr uint16_t kPrimaryFbSlotStop                 = 185u;
constexpr uint16_t kPrimaryFbSlotMessage              = 230u;
constexpr uint16_t kPrimaryFbSlotDoI2CRequest         = 271u;
constexpr uint16_t kPrimaryFbSlotSetGammaTable5       = 273u;
constexpr uint16_t kPrimaryFbSlotIsConsoleDevice      = 305u;
constexpr uint16_t kPrimaryFbSlotGetApertureRange     = 309u;
constexpr uint16_t kPrimaryFbSlotGetVRAMRange         = 310u;
constexpr uint16_t kPrimaryFbSlotEnableController     = 311u;
constexpr uint16_t kPrimaryFbSlotGetPixelFormats      = 312u;
constexpr uint16_t kPrimaryFbSlotGetDisplayModeCount  = 313u;
constexpr uint16_t kPrimaryFbSlotGetDisplayModes      = 314u;
constexpr uint16_t kPrimaryFbSlotGetInfoForMode       = 315u;
constexpr uint16_t kPrimaryFbSlotGetPixelFmtsForMode  = 316u;
constexpr uint16_t kPrimaryFbSlotGetPixelInfo         = 317u;
constexpr uint16_t kPrimaryFbSlotGetCurrentMode       = 318u;
constexpr uint16_t kPrimaryFbSlotSetDisplayMode       = 319u;
constexpr uint16_t kPrimaryFbSlotGetStartupMode       = 322u;
constexpr uint16_t kPrimaryFbSlotSetCLUTWithEntries   = 323u;
constexpr uint16_t kPrimaryFbSlotSetGammaTable4       = 324u;
constexpr uint16_t kPrimaryFbSlotSetAttribute         = 325u;
constexpr uint16_t kPrimaryFbSlotGetAttribute         = 326u;
constexpr uint16_t kPrimaryFbSlotGetTimingInfo        = 327u;
constexpr uint16_t kPrimaryFbSlotValidateTiming       = 328u;
constexpr uint16_t kPrimaryFbSlotSetDetailedTimings   = 329u;
constexpr uint16_t kPrimaryFbSlotGetConnectionCount   = 330u;
constexpr uint16_t kPrimaryFbSlotSetAttrForConn       = 331u;
constexpr uint16_t kPrimaryFbSlotGetAttrForConn       = 332u;
constexpr uint16_t kPrimaryFbSlotConvertCursor        = 333u;
constexpr uint16_t kPrimaryFbSlotSetCursorImage       = 334u;
constexpr uint16_t kInvalidVtableSlot                 = 0xFFFFu;
constexpr uint16_t kPrimaryFbSlotSetCursorState       = 335u;
constexpr uint16_t kPrimaryFbSlotHasDDCConnect        = 344u;
constexpr uint16_t kPrimaryFbSlotGetDDCBlock          = 345u;
constexpr uint16_t kPrimaryFbSlotRegisterInterrupt    = 346u;
constexpr uint16_t kPrimaryFbSlotUnregisterInterrupt  = 347u;
constexpr uint16_t kPrimaryFbSlotSetInterruptState    = 348u;

constexpr uint32_t kPrimaryFbOverrideCount = 41u;
constexpr uint32_t kIOFramebufferPureCount = 8u;
constexpr uint16_t kIOFramebufferPureSlots[kIOFramebufferPureCount] = {
    kPrimaryFbSlotGetApertureRange,
    kPrimaryFbSlotGetPixelFormats,
    kPrimaryFbSlotGetDisplayModeCount,
    kPrimaryFbSlotGetDisplayModes,
    kPrimaryFbSlotGetInfoForMode,
    kPrimaryFbSlotGetPixelFmtsForMode,
    kPrimaryFbSlotGetPixelInfo,
    kPrimaryFbSlotGetCurrentMode,
};

struct PrimaryFbSlotMap {
    uint16_t d1;
    uint16_t d0;
    uint16_t getMetaClass;
    uint16_t free;
    uint16_t setProperties;
    uint16_t probe;
    uint16_t start;
    uint16_t stop;
    uint16_t message;
    uint16_t doI2CRequest;
    uint16_t setGammaTable5;
    uint16_t isConsoleDevice;
    uint16_t getApertureRange;
    uint16_t getVRAMRange;
    uint16_t enableController;
    uint16_t getPixelFormats;
    uint16_t getDisplayModeCount;
    uint16_t getDisplayModes;
    uint16_t getInfoForMode;
    uint16_t getPixelFmtsForMode;
    uint16_t getPixelInfo;
    uint16_t getCurrentMode;
    uint16_t setDisplayMode;
    uint16_t getStartupMode;
    uint16_t setCLUTWithEntries;
    uint16_t setGammaTable4;
    uint16_t setAttribute;
    uint16_t getAttribute;
    uint16_t getTimingInfo;
    uint16_t validateTiming;
    uint16_t setDetailedTimings;
    uint16_t getConnectionCount;
    uint16_t setAttrForConn;
    uint16_t getAttrForConn;
    uint16_t setCursorImage;
    uint16_t setCursorState;
    uint16_t hasDDCConnect;
    uint16_t getDDCBlock;
    uint16_t registerInterrupt;
    uint16_t unregisterInterrupt;
    uint16_t setInterruptState;
};

struct MacOSBuildId {
    uint16_t major;
    char     train;
    uint16_t minor;
};

inline bool parse_macos_build_id(const char *s, MacOSBuildId &out) {
    if (!s || !*s) return false;
    uint32_t maj = 0u;
    uint32_t majDigits = 0u;
    while (*s >= '0' && *s <= '9') {
        maj = maj * 10u + static_cast<uint32_t>(*s - '0');
        ++s;
        ++majDigits;
        if (majDigits > 4u || maj > 9999u) return false;
    }
    if (majDigits == 0u || *s < 'A' || *s > 'Z') return false;
    const char tr = *s++;
    uint32_t minv = 0u;
    uint32_t minDigits = 0u;
    while (*s >= '0' && *s <= '9') {
        minv = minv * 10u + static_cast<uint32_t>(*s - '0');
        ++s;
        ++minDigits;
        if (minDigits > 4u || minv > 9999u) return false;
    }
    if (minDigits == 0u || *s != '\0') return false;
    out.major = static_cast<uint16_t>(maj);
    out.train = tr;
    out.minor = static_cast<uint16_t>(minv);
    return true;
}

struct IOFramebufferBuildLayout {
    MacOSBuildId     build;
    uint32_t         classSize;
    uint32_t         nslots;
    PrimaryFbSlotMap slots;
};

constexpr PrimaryFbSlotMap kBaselineIOFramebufferSlots = {
    kPrimaryFbSlotD1,
    kPrimaryFbSlotD0,
    kPrimaryFbSlotGetMetaClass,
    kPrimaryFbSlotFree,
    kPrimaryFbSlotSetProperties,
    kPrimaryFbSlotProbe,
    kPrimaryFbSlotStart,
    kPrimaryFbSlotStop,
    kPrimaryFbSlotMessage,
    kPrimaryFbSlotDoI2CRequest,
    kPrimaryFbSlotSetGammaTable5,
    kPrimaryFbSlotIsConsoleDevice,
    kPrimaryFbSlotGetApertureRange,
    kPrimaryFbSlotGetVRAMRange,
    kPrimaryFbSlotEnableController,
    kPrimaryFbSlotGetPixelFormats,
    kPrimaryFbSlotGetDisplayModeCount,
    kPrimaryFbSlotGetDisplayModes,
    kPrimaryFbSlotGetInfoForMode,
    kPrimaryFbSlotGetPixelFmtsForMode,
    kPrimaryFbSlotGetPixelInfo,
    kPrimaryFbSlotGetCurrentMode,
    kPrimaryFbSlotSetDisplayMode,
    kPrimaryFbSlotGetStartupMode,
    kPrimaryFbSlotSetCLUTWithEntries,
    kPrimaryFbSlotSetGammaTable4,
    kPrimaryFbSlotSetAttribute,
    kPrimaryFbSlotGetAttribute,
    kPrimaryFbSlotGetTimingInfo,
    kPrimaryFbSlotValidateTiming,
    kPrimaryFbSlotSetDetailedTimings,
    kPrimaryFbSlotGetConnectionCount,
    kPrimaryFbSlotSetAttrForConn,
    kPrimaryFbSlotGetAttrForConn,
    kPrimaryFbSlotSetCursorImage,
    kPrimaryFbSlotSetCursorState,
    kPrimaryFbSlotHasDDCConnect,
    kPrimaryFbSlotGetDDCBlock,
    kPrimaryFbSlotRegisterInterrupt,
    kPrimaryFbSlotUnregisterInterrupt,
    kPrimaryFbSlotSetInterruptState,
};

constexpr IOFramebufferBuildLayout kVerifiedIOFramebufferLayouts[] = {
    { { 25u, 'G', 83u  }, 464u, 350u, kBaselineIOFramebufferSlots },
    { { 25u, 'G', 332u }, 464u, 350u, kBaselineIOFramebufferSlots },
};
constexpr uint32_t kVerifiedIOFramebufferLayoutCount =
    static_cast<uint32_t>(sizeof(kVerifiedIOFramebufferLayouts) / sizeof(kVerifiedIOFramebufferLayouts[0]));

inline const IOFramebufferBuildLayout *find_verified_ioframebuffer_layout(const char *buildTag) {
    MacOSBuildId parsed {};
    if (!parse_macos_build_id(buildTag, parsed)) return nullptr;
    for (uint32_t i = 0u; i < kVerifiedIOFramebufferLayoutCount; ++i) {
        const MacOSBuildId &b = kVerifiedIOFramebufferLayouts[i].build;
        if (b.major == parsed.major && b.train == parsed.train && b.minor == parsed.minor) {
            return &kVerifiedIOFramebufferLayouts[i];
        }
    }
    return nullptr;
}

enum class LateBindStatus : uint32_t {
    kOk = 0,
    kDisabled,
    kInvalidHeader,
    kMissingFileset,
    kMissingSymtab,
    kMissingUuid,
    kMissingTextSegment,
    kMissingSymbol,
    kSlideMismatch,
    kSlideUnaligned,
    kNonCanonicalAddress,
    kUuidMismatch,
    kClassSizeMismatch,
    kVtableBadHeader,
    kVtableSlotNull,
    kVtableNotTerminated,
    kVtableSlotMismatch,
    kVtablePureMismatch,
    kPrologueOutsideText,
    kPrologueInvalid,
    kSynthBufferTooSmall,
    kSynthBadPatchSlot,
    kSynthPatchOutsideOwnText,
    kSynthPatchEqualsParent,
    kSynthDuplicatePatch,
    kSynthPureRemaining,
    kSynthVerifyFailed,
    kLayoutInvalid,
    kOpenFailed,
    kReadFailed,
    kMetaClassRegFailed,
    kWaitingSysKC,
    kTimedOut,
};

inline const char *status_name(LateBindStatus st) {
    switch (st) {
    case LateBindStatus::kOk:                       return "ok";
    case LateBindStatus::kDisabled:                 return "disabled";
    case LateBindStatus::kInvalidHeader:            return "invalid-header";
    case LateBindStatus::kMissingFileset:           return "missing-fileset";
    case LateBindStatus::kMissingSymtab:            return "missing-symtab";
    case LateBindStatus::kMissingUuid:              return "missing-uuid";
    case LateBindStatus::kMissingTextSegment:       return "missing-text-segment";
    case LateBindStatus::kMissingSymbol:            return "missing-symbol";
    case LateBindStatus::kSlideMismatch:            return "slide-mismatch";
    case LateBindStatus::kSlideUnaligned:           return "slide-unaligned";
    case LateBindStatus::kNonCanonicalAddress:      return "non-canonical-address";
    case LateBindStatus::kUuidMismatch:             return "uuid-mismatch";
    case LateBindStatus::kClassSizeMismatch:        return "class-size-mismatch";
    case LateBindStatus::kVtableBadHeader:          return "vtable-bad-header";
    case LateBindStatus::kVtableSlotNull:           return "vtable-slot-null";
    case LateBindStatus::kVtableNotTerminated:      return "vtable-not-terminated";
    case LateBindStatus::kVtableSlotMismatch:       return "vtable-slot-mismatch";
    case LateBindStatus::kVtablePureMismatch:       return "vtable-pure-mismatch";
    case LateBindStatus::kPrologueOutsideText:      return "prologue-outside-text";
    case LateBindStatus::kPrologueInvalid:          return "prologue-invalid";
    case LateBindStatus::kSynthBufferTooSmall:      return "synth-buffer-too-small";
    case LateBindStatus::kSynthBadPatchSlot:        return "synth-bad-patch-slot";
    case LateBindStatus::kSynthPatchOutsideOwnText: return "synth-patch-outside-own-text";
    case LateBindStatus::kSynthPatchEqualsParent:   return "synth-patch-equals-parent";
    case LateBindStatus::kSynthDuplicatePatch:      return "synth-duplicate-patch";
    case LateBindStatus::kSynthPureRemaining:       return "synth-pure-remaining";
    case LateBindStatus::kSynthVerifyFailed:        return "synth-verify-failed";
    case LateBindStatus::kLayoutInvalid:            return "layout-invalid";
    case LateBindStatus::kOpenFailed:               return "open-failed";
    case LateBindStatus::kReadFailed:               return "read-failed";
    case LateBindStatus::kMetaClassRegFailed:       return "metaclass-reg-failed";
    case LateBindStatus::kWaitingSysKC:             return "waiting-syskc";
    case LateBindStatus::kTimedOut:                 return "timeout";
    }
    return "unknown";
}

// Bounded deferred retry policy for early BootKC boot before kernelmanagerd
// finishes indexing SystemKernelExtensions.kc and loading IOGraphicsFamily.
constexpr uint32_t kDeferredTimeoutMs     = 45000u;
constexpr uint32_t kBootFbHoldDeadlineMs  = kDeferredTimeoutMs + 15000u;
constexpr uint32_t kRetryPollMs           = 500u;
constexpr uint32_t kDemandLoadIntervalMs  = 2000u;

enum class HoldWatchdogAction : uint8_t {
    kKeep = 0,
    kReleaseToIondrv,
};

// Self-watchdog decision for GarnetBootFramebufferHold: release to IONDRV if the
// deadline elapsed while the driver is still active and neither published nor released.
inline HoldWatchdogAction hold_watchdog_decide(bool personalityPublished,
                                               bool holdReleased,
                                               bool driverStopping) {
    if (personalityPublished || holdReleased || driverStopping) {
        return HoldWatchdogAction::kKeep;
    }
    return HoldWatchdogAction::kReleaseToIondrv;
}

// Only transient boot-order readiness errors may retry; every slide, UUID,
// class-size, prologue, vtable, and layout mismatch fails closed immediately.
inline bool is_retryable_status(LateBindStatus st) {
    return st == LateBindStatus::kMissingSymbol || st == LateBindStatus::kOpenFailed;
}

enum class RetryAction : uint8_t {
    kDone = 0,
    kRetry,
    kTimeout,
    kFailClosed,
};

struct RetryDecision {
    RetryAction    action            { RetryAction::kFailClosed };
    LateBindStatus terminalStatus    { LateBindStatus::kDisabled };
    uint32_t       sleepMs           { 0u };
    bool           requestDemandLoad { false };
};

inline RetryDecision evaluate_retry_step(LateBindStatus attemptStatus,
                                         uint32_t elapsedMs,
                                         uint32_t lastDemandLoadMs,
                                         bool gfxJustArrived,
                                         uint32_t timeoutMs = kDeferredTimeoutMs,
                                         uint32_t pollMs = kRetryPollMs,
                                         uint32_t demandIntervalMs = kDemandLoadIntervalMs) {
    if (attemptStatus == LateBindStatus::kOk) {
        return { RetryAction::kDone, LateBindStatus::kOk, 0u, false };
    }
    if (!is_retryable_status(attemptStatus)) {
        return { RetryAction::kFailClosed, attemptStatus, 0u, false };
    }
    if (elapsedMs >= timeoutMs) {
        return { RetryAction::kTimeout, LateBindStatus::kTimedOut, 0u, false };
    }
    const uint32_t rem = timeoutMs - elapsedMs;
    const uint32_t sleepMs = (rem < pollMs) ? rem : pollMs;
    const bool cadenceDue = (elapsedMs >= lastDemandLoadMs) && ((elapsedMs - lastDemandLoadMs) >= demandIntervalMs);
    return { RetryAction::kRetry, LateBindStatus::kWaitingSysKC, sleepMs, gfxJustArrived || cadenceDue };
}

// Opt-in activation gate:
//  - compiledLateBind=false (default AuxKC): stays disabled unless garnet-bootkc=1 requests diagnostic dry-run.
//  - compiledLateBind=true  (GARNET_BOOTKC_LATEBIND=1): enabled by default, disabled cleanly by garnet-bootkc=0.
inline bool bootkc_latebind_active(bool compiledLateBind, bool bootArgPresent, uint32_t bootArgValue) {
    if (bootArgPresent && bootArgValue == 0u) return false;
    return compiledLateBind || (bootArgPresent && bootArgValue != 0u);
}

inline bool is_canonical_kernel_addr(uint64_t addr) {
    return addr >= kKernelCanonicalMin;
}

inline bool is_valid_syskc_disk_addr(uint64_t addr) {
    return (addr > 0ULL && addr < kMaxSysKCFileBytes) || is_canonical_kernel_addr(addr);
}

// Validate a 32-character lowercase hexadecimal kext build UUID string.
inline bool build_uuid_well_formed(const char *s, bool rejectAllZero = false) {
    if (!s) return false;
    bool anyNonZero = false;
    for (size_t i = 0u; i < 32u; ++i) {
        const char c = s[i];
        const bool isHex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!isHex) return false;
        if (c != '0') anyNonZero = true;
    }
    if (s[32u] != '\0') return false;
    return !rejectAllZero || anyNonZero;
}

inline uint32_t read_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0])
         | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t read_le64(const uint8_t *p) {
    return static_cast<uint64_t>(read_le32(p))
         | (static_cast<uint64_t>(read_le32(p + 4)) << 32);
}

inline bool cstr_equals_bounded(const uint8_t *buf, size_t maxLen, const char *target) {
    if (!buf || !target) return false;
    size_t i = 0u;
    while (i < maxLen && target[i] != '\0') {
        if (buf[i] != static_cast<uint8_t>(target[i])) return false;
        ++i;
    }
    if (target[i] != '\0') return false;
    return (i == maxLen) || (buf[i] == 0u);
}

struct FilesetEntrySlice {
    uint64_t vmaddr  { 0 };
    uint64_t fileoff { 0 };
};

struct SubimageMeta {
    uint8_t  uuid[16]     {};
    bool     hasUuid      { false };
    uint32_t symoff       { 0 };
    uint32_t nsyms        { 0 };
    uint32_t stroff       { 0 };
    uint32_t strsize      { 0 };
    bool     hasSymtab    { false };
    uint64_t textVmAddr   { 0 };
    uint64_t textVmSize   { 0 };
    bool     hasTextSeg   { false };
};

// Parse top-level MH_FILESET mach_header_64 + load commands and find LC_FILESET_ENTRY for targetBundleID.
inline LateBindStatus parse_fileset_entry(const uint8_t *hdrBuf, size_t hdrLen,
                                          uint64_t fileSize, const char *targetBundleID,
                                          FilesetEntrySlice &out) {
    out = FilesetEntrySlice {};
    if (!hdrBuf || !targetBundleID || hdrLen < 32u || fileSize < 32u || fileSize > kMaxSysKCFileBytes) {
        return LateBindStatus::kInvalidHeader;
    }
    const uint32_t magic      = read_le32(hdrBuf + 0u);
    const uint32_t cputype    = read_le32(hdrBuf + 4u);
    const uint32_t filetype   = read_le32(hdrBuf + 12u);
    const uint32_t ncmds      = read_le32(hdrBuf + 16u);
    const uint32_t sizeofcmds = read_le32(hdrBuf + 20u);
    if (magic != kMachMagic64 || cputype != kCpuTypeX86_64 || filetype != kFileTypeFileset) {
        return LateBindStatus::kInvalidHeader;
    }
    if (ncmds == 0u || sizeofcmds < 8u || sizeofcmds > hdrLen - 32u ||
        32ULL + static_cast<uint64_t>(sizeofcmds) > fileSize) {
        return LateBindStatus::kInvalidHeader;
    }

    size_t off = 32u;
    const size_t end = 32u + static_cast<size_t>(sizeofcmds);
    for (uint32_t i = 0u; i < ncmds; ++i) {
        if (off + 8u > end) return LateBindStatus::kInvalidHeader;
        const uint32_t cmd     = read_le32(hdrBuf + off);
        const uint32_t cmdsize = read_le32(hdrBuf + off + 4u);
        if (cmdsize < 8u || cmdsize > end - off) return LateBindStatus::kInvalidHeader;

        if (cmd == kLcFilesetEntry && cmdsize >= 32u) {
            const uint64_t vmaddr  = read_le64(hdrBuf + off + 8u);
            const uint64_t fileoff = read_le64(hdrBuf + off + 16u);
            const uint32_t nameOff = read_le32(hdrBuf + off + 24u);
            if (nameOff >= 24u && nameOff < cmdsize) {
                const size_t avail = static_cast<size_t>(cmdsize - nameOff);
                if (cstr_equals_bounded(hdrBuf + off + nameOff, avail, targetBundleID)) {
                    if (fileoff + 32ULL > fileSize || !is_valid_syskc_disk_addr(vmaddr)) {
                        return LateBindStatus::kInvalidHeader;
                    }
                    out.vmaddr = vmaddr;
                    out.fileoff = fileoff;
                    return LateBindStatus::kOk;
                }
            }
        }
        off += static_cast<size_t>(cmdsize);
    }
    return LateBindStatus::kMissingFileset;
}

// Parse an embedded kext mach_header_64 (at fileoff inside SystemKC or live in memory)
// extracting LC_UUID, LC_SYMTAB, and __TEXT LC_SEGMENT_64.
inline LateBindStatus parse_subimage_meta(const uint8_t *hdrBuf, size_t hdrLen,
                                          uint64_t fileSize, bool requireSymtab,
                                          SubimageMeta &out) {
    out = SubimageMeta {};
    if (!hdrBuf || hdrLen < 32u) return LateBindStatus::kInvalidHeader;

    const uint32_t magic      = read_le32(hdrBuf + 0u);
    const uint32_t cputype    = read_le32(hdrBuf + 4u);
    const uint32_t filetype   = read_le32(hdrBuf + 12u);
    const uint32_t ncmds      = read_le32(hdrBuf + 16u);
    const uint32_t sizeofcmds = read_le32(hdrBuf + 20u);
    if (magic != kMachMagic64 || cputype != kCpuTypeX86_64 ||
        (filetype != kFileTypeKextBundle && filetype != kFileTypeFileset)) {
        return LateBindStatus::kInvalidHeader;
    }
    if (ncmds == 0u || sizeofcmds < 8u || sizeofcmds > hdrLen - 32u) {
        return LateBindStatus::kInvalidHeader;
    }

    size_t off = 32u;
    const size_t end = 32u + static_cast<size_t>(sizeofcmds);
    for (uint32_t i = 0u; i < ncmds; ++i) {
        if (off + 8u > end) return LateBindStatus::kInvalidHeader;
        const uint32_t cmd     = read_le32(hdrBuf + off);
        const uint32_t cmdsize = read_le32(hdrBuf + off + 4u);
        if (cmdsize < 8u || cmdsize > end - off) return LateBindStatus::kInvalidHeader;

        if (cmd == kLcUuid && cmdsize >= 24u) {
            memcpy(out.uuid, hdrBuf + off + 8u, 16u);
            out.hasUuid = true;
        } else if (cmd == kLcSymtab && cmdsize >= 24u) {
            const uint32_t symoff  = read_le32(hdrBuf + off + 8u);
            const uint32_t nsyms   = read_le32(hdrBuf + off + 12u);
            const uint32_t stroff  = read_le32(hdrBuf + off + 16u);
            const uint32_t strsize = read_le32(hdrBuf + off + 20u);
            if (nsyms > 0u && nsyms <= kMaxSymtabEntries &&
                strsize > 0u && strsize <= kMaxStrtabBytes) {
                const uint64_t symEnd = static_cast<uint64_t>(symoff) + static_cast<uint64_t>(nsyms) * 16ULL;
                const uint64_t strEnd = static_cast<uint64_t>(stroff) + static_cast<uint64_t>(strsize);
                if (fileSize == 0ULL || (symEnd <= fileSize && strEnd <= fileSize)) {
                    out.symoff = symoff;
                    out.nsyms = nsyms;
                    out.stroff = stroff;
                    out.strsize = strsize;
                    out.hasSymtab = true;
                }
            }
        } else if (cmd == kLcSegment64 && cmdsize >= 72u) {
            const uint8_t *segName = hdrBuf + off + 8u;
            if (cstr_equals_bounded(segName, 16u, "__TEXT") ||
                cstr_equals_bounded(segName, 16u, "__TEXT_EXEC")) {
                const uint64_t vmaddr = read_le64(hdrBuf + off + 24u);
                const uint64_t vmsize = read_le64(hdrBuf + off + 32u);
                if (vmsize > 0ULL && is_valid_syskc_disk_addr(vmaddr)) {
                    // Prefer __TEXT_EXEC if present, otherwise __TEXT.
                    if (!out.hasTextSeg || cstr_equals_bounded(segName, 16u, "__TEXT_EXEC")) {
                        out.textVmAddr = vmaddr;
                        out.textVmSize = vmsize;
                        out.hasTextSeg = true;
                    }
                }
            }
        }
        off += static_cast<size_t>(cmdsize);
    }

    if (!out.hasUuid) return LateBindStatus::kMissingUuid;
    if (requireSymtab && !out.hasSymtab) return LateBindStatus::kMissingSymtab;
    if (!out.hasTextSeg) return LateBindStatus::kMissingTextSegment;
    return LateBindStatus::kOk;
}

struct SymbolQuery {
    const char *name     { nullptr };
    uint64_t    diskAddr { 0 };
    bool        found    { false };
};

// Bounded single-pass nlist_64 scan resolving an array of symbol queries.
inline LateBindStatus resolve_symtab_queries(const uint8_t *nlistBuf, uint32_t nsyms,
                                             const uint8_t *strBuf, uint32_t strsize,
                                             SymbolQuery *queries, uint32_t nQueries) {
    if (!nlistBuf || !strBuf || !queries || nQueries == 0u ||
        nsyms == 0u || nsyms > kMaxSymtabEntries || strsize == 0u || strsize > kMaxStrtabBytes) {
        return LateBindStatus::kMissingSymtab;
    }
    uint32_t remaining = 0u;
    for (uint32_t q = 0u; q < nQueries; ++q) {
        queries[q].diskAddr = 0ULL;
        queries[q].found = false;
        if (queries[q].name && queries[q].name[0] != '\0') ++remaining;
    }
    if (remaining == 0u) return LateBindStatus::kMissingSymbol;

    for (uint32_t i = 0u; i < nsyms && remaining > 0u; ++i) {
        const uint8_t *ent = nlistBuf + static_cast<size_t>(i) * 16u;
        const uint32_t strx  = read_le32(ent + 0u);
        const uint8_t  ntype = ent[4u];
        const uint64_t nval  = read_le64(ent + 8u);

        // Skip stab/debug entries and undefined entries.
        if ((ntype & 0xE0u) != 0u) continue;
        if ((ntype & 0x0Eu) == 0u) continue;
        if (strx >= strsize || !is_valid_syskc_disk_addr(nval)) continue;

        const size_t avail = static_cast<size_t>(strsize - strx);
        for (uint32_t q = 0u; q < nQueries; ++q) {
            if (queries[q].found || !queries[q].name) continue;
            if (cstr_equals_bounded(strBuf + strx, avail, queries[q].name)) {
                queries[q].diskAddr = nval;
                queries[q].found = true;
                --remaining;
                break;
            }
        }
    }
    return (remaining == 0u) ? LateBindStatus::kOk : LateBindStatus::kMissingSymbol;
}

// Gate 1A: Dual-anchor KASLR slide proof across IOGraphicsFamily + IOAcceleratorFamily2.
inline LateBindStatus verify_dual_anchor_slide(uint64_t liveGfxMeta, uint64_t diskGfxMeta,
                                               uint64_t liveAccMeta, uint64_t diskAccMeta,
                                               uint64_t &outSlide) {
    outSlide = 0ULL;
    if (!is_canonical_kernel_addr(liveGfxMeta) || !is_valid_syskc_disk_addr(diskGfxMeta) ||
        !is_canonical_kernel_addr(liveAccMeta) || !is_valid_syskc_disk_addr(diskAccMeta)) {
        return LateBindStatus::kNonCanonicalAddress;
    }
    const uint64_t slideGfx = liveGfxMeta - diskGfxMeta;
    const uint64_t slideAcc = liveAccMeta - diskAccMeta;
    if (slideGfx != slideAcc) {
        return LateBindStatus::kSlideMismatch;
    }
    if ((slideGfx & kPageMask) != 0ULL) {
        return LateBindStatus::kSlideUnaligned;
    }
    outSlide = slideGfx;
    return LateBindStatus::kOk;
}

// Single-anchor slide check (for PrimaryFB-only bringup before IOAcceleratorFamily2 loads).
inline LateBindStatus verify_single_anchor_slide(uint64_t liveMeta, uint64_t diskMeta,
                                                 uint64_t &outSlide) {
    outSlide = 0ULL;
    if (!is_canonical_kernel_addr(liveMeta) || !is_valid_syskc_disk_addr(diskMeta)) {
        return LateBindStatus::kNonCanonicalAddress;
    }
    const uint64_t slide = liveMeta - diskMeta;
    if ((slide & kPageMask) != 0ULL) {
        return LateBindStatus::kSlideUnaligned;
    }
    outSlide = slide;
    return LateBindStatus::kOk;
}

// Gate 1B: Exact 16-byte LC_UUID verification between on-disk SysKC subimage and live kernel memory.
inline LateBindStatus verify_live_uuid(const uint8_t diskUuid[16], const uint8_t liveUuid[16]) {
    if (!diskUuid || !liveUuid) return LateBindStatus::kUuidMismatch;
    uint8_t diff = 0u;
    for (size_t i = 0u; i < 16u; ++i) {
        diff |= static_cast<uint8_t>(diskUuid[i] ^ liveUuid[i]);
    }
    return (diff == 0u) ? LateBindStatus::kOk : LateBindStatus::kUuidMismatch;
}

// Gate 2A: Verify a resolved SysKC non-virtual function (C2, D2, handleEvent, etc.) lies inside
// the owning fileset's slid __TEXT range and starts with an x86_64 frame prologue
// (55 48 89 E5 / 55 48 8B EC), optionally preceded by an endbr64 prefix (F3 0F 1E FA).
inline LateBindStatus verify_x86_64_prologue(const uint8_t bytes[8], uint64_t liveAddr,
                                             uint64_t textLo, uint64_t textHi) {
    if (!bytes || !is_canonical_kernel_addr(liveAddr)) return LateBindStatus::kNonCanonicalAddress;
    if (textHi <= textLo || liveAddr < textLo || liveAddr >= textHi) {
        return LateBindStatus::kPrologueOutsideText;
    }
    const uint8_t *p = bytes;
    if (p[0] == 0xF3u && p[1] == 0x0Fu && p[2] == 0x1Eu && p[3] == 0xFAu) {
        p += 4u;
    }
    const bool movRbpRsp =
        (p[2] == 0x89u && p[3] == 0xE5u) ||
        (p[2] == 0x8Bu && p[3] == 0xECu);
    if (p[0] != 0x55u || p[1] != 0x48u || !movRbpRsp) {
        return LateBindStatus::kPrologueInvalid;
    }
    return LateBindStatus::kOk;
}

struct ParentClassSpec {
    const char *leafName;
    const char *parentName;
    uint32_t    expectedParentSize;
    uint32_t    expectedNSlots;
};

struct VtableSlotCheck {
    uint16_t slot;
    uint64_t expectedLiveAddr; // ignored when isPureVirtual == true
    bool     isPureVirtual;
};

struct VtableGateDetail {
    LateBindStatus status       { LateBindStatus::kOk };
    uint32_t       failingSlot  { 0u };
    uint64_t       actualVal    { 0ULL };
    uint64_t       expectedVal  { 0ULL };
    uint32_t       checkedSlots { 0u };
};

// Gate 2B: Verify live parent class size, Itanium vtable header (offset-to-top == 0, RTTI == 0),
// non-zero canonical slots [0..nslots-1], exact zero terminator at [nslots], and every pinned slot check.
inline VtableGateDetail verify_parent_vtable(const uintptr_t *liveVtWithHdr,
                                             uint32_t liveClassSize,
                                             const ParentClassSpec &spec,
                                             const VtableSlotCheck *checks,
                                             uint32_t numChecks,
                                             uintptr_t pureVirtualAddr) {
    VtableGateDetail det {};
    if (!liveVtWithHdr || spec.expectedNSlots == 0u || spec.expectedNSlots > kMaxVtableSlots) {
        det.status = LateBindStatus::kInvalidHeader;
        return det;
    }
    if (liveClassSize != spec.expectedParentSize) {
        det.status = LateBindStatus::kClassSizeMismatch;
        det.actualVal = liveClassSize;
        det.expectedVal = spec.expectedParentSize;
        return det;
    }
    if (liveVtWithHdr[0] != 0u || liveVtWithHdr[1] != 0u) {
        det.status = LateBindStatus::kVtableBadHeader;
        det.actualVal = liveVtWithHdr[0] != 0u ? liveVtWithHdr[0] : liveVtWithHdr[1];
        return det;
    }
    const uintptr_t *slots = liveVtWithHdr + kVtableHeaderPtrs;
    for (uint32_t i = 0u; i < spec.expectedNSlots; ++i) {
        det.checkedSlots = i + 1u;
        if (slots[i] == 0u) {
            det.status = LateBindStatus::kVtableSlotNull;
            det.failingSlot = i;
            return det;
        }
        if (!is_canonical_kernel_addr(static_cast<uint64_t>(slots[i]))) {
            det.status = LateBindStatus::kNonCanonicalAddress;
            det.failingSlot = i;
            det.actualVal = static_cast<uint64_t>(slots[i]);
            return det;
        }
    }
    if (slots[spec.expectedNSlots] != 0u) {
        det.status = LateBindStatus::kVtableNotTerminated;
        det.failingSlot = spec.expectedNSlots;
        det.actualVal = static_cast<uint64_t>(slots[spec.expectedNSlots]);
        return det;
    }

    for (uint32_t c = 0u; c < numChecks; ++c) {
        const VtableSlotCheck &chk = checks[c];
        if (chk.slot >= spec.expectedNSlots) {
            det.status = LateBindStatus::kVtableSlotMismatch;
            det.failingSlot = chk.slot;
            return det;
        }
        const uint64_t got = static_cast<uint64_t>(slots[chk.slot]);
        if (chk.isPureVirtual) {
            if (pureVirtualAddr == 0u || got != static_cast<uint64_t>(pureVirtualAddr)) {
                det.status = LateBindStatus::kVtablePureMismatch;
                det.failingSlot = chk.slot;
                det.actualVal = got;
                det.expectedVal = static_cast<uint64_t>(pureVirtualAddr);
                return det;
            }
        } else if (got != chk.expectedLiveAddr) {
            det.status = LateBindStatus::kVtableSlotMismatch;
            det.failingSlot = chk.slot;
            det.actualVal = got;
            det.expectedVal = chk.expectedLiveAddr;
            return det;
        }
    }
    return det;
}

struct SlotPatch {
    uint16_t  slot;
    uintptr_t fnAddr;
};

// Runtime vtable synthesizer: clones parent's live vtable (header + nslots + trailing 0 terminator),
// patches only the declared override slots (each validated inside [ownTextLo, ownTextHi) and distinct
// from parent's slot), and runs full slot-by-slot parity verification before returning kOk.
inline LateBindStatus synthesize_vtable(uintptr_t *dstWithHdr,
                                        size_t dstCapPtrs,
                                        const uintptr_t *parentWithHdr,
                                        uint32_t nslots,
                                        const SlotPatch *patches,
                                        uint32_t numPatches,
                                        uintptr_t ownTextLo,
                                        uintptr_t ownTextHi,
                                        uint32_t *outFailingSlot = nullptr,
                                        uintptr_t pureVirtualAddr = 0u) {
    if (outFailingSlot) *outFailingSlot = 0u;
    if (!dstWithHdr || !parentWithHdr || nslots == 0u || nslots > kMaxVtableSlots) {
        return LateBindStatus::kInvalidHeader;
    }
    if (dstCapPtrs < static_cast<size_t>(nslots) + kVtableHeaderPtrs + 1u) {
        return LateBindStatus::kSynthBufferTooSmall;
    }
    if (ownTextHi <= ownTextLo) {
        return LateBindStatus::kSynthPatchOutsideOwnText;
    }

    // Clone header (2 ptrs) + all nslots + explicit zero terminator.
    memcpy(dstWithHdr, parentWithHdr, (static_cast<size_t>(nslots) + kVtableHeaderPtrs) * sizeof(uintptr_t));
    dstWithHdr[kVtableHeaderPtrs + nslots] = 0u;

    // Validate & apply patches, rejecting duplicates, OOB slots, or non-local pointers.
    for (uint32_t p = 0u; p < numPatches; ++p) {
        const uint16_t s = patches[p].slot;
        const uintptr_t fn = patches[p].fnAddr;
        if (s >= nslots) {
            if (outFailingSlot) *outFailingSlot = s;
            return LateBindStatus::kSynthBadPatchSlot;
        }
        for (uint32_t prev = 0u; prev < p; ++prev) {
            if (patches[prev].slot == s) {
                if (outFailingSlot) *outFailingSlot = s;
                return LateBindStatus::kSynthDuplicatePatch;
            }
        }
        if (fn < ownTextLo || fn >= ownTextHi) {
            if (outFailingSlot) *outFailingSlot = s;
            return LateBindStatus::kSynthPatchOutsideOwnText;
        }
        if (fn == parentWithHdr[kVtableHeaderPtrs + s]) {
            if (outFailingSlot) *outFailingSlot = s;
            return LateBindStatus::kSynthPatchEqualsParent;
        }
        dstWithHdr[kVtableHeaderPtrs + s] = fn;
    }

    // Full post-synthesis parity check (identical invariant to garnetaccel::gate_compare),
    // plus fail-closed rejection if any ___cxa_pure_virtual slot remains unpatched.
    const uintptr_t *ours = dstWithHdr + kVtableHeaderPtrs;
    const uintptr_t *fam  = parentWithHdr + kVtableHeaderPtrs;
    for (uint32_t i = 0u; i < nslots; ++i) {
        if (pureVirtualAddr != 0u && ours[i] == pureVirtualAddr) {
            if (outFailingSlot) *outFailingSlot = i;
            return LateBindStatus::kSynthPureRemaining;
        }
        bool isPatched = false;
        for (uint32_t p = 0u; p < numPatches; ++p) {
            if (patches[p].slot == i) { isPatched = true; break; }
        }
        if (isPatched) {
            if (ours[i] < ownTextLo || ours[i] >= ownTextHi || ours[i] == fam[i]) {
                if (outFailingSlot) *outFailingSlot = i;
                return LateBindStatus::kSynthVerifyFailed;
            }
        } else if (ours[i] != fam[i]) {
            if (outFailingSlot) *outFailingSlot = i;
            return LateBindStatus::kSynthVerifyFailed;
        }
    }
    if (ours[nslots] != 0u || fam[nslots] != 0u) {
        if (outFailingSlot) *outFailingSlot = nslots;
        return LateBindStatus::kSynthVerifyFailed;
    }
    return LateBindStatus::kOk;
}

// Validate LateInstance<ParentSize, Extra> memory layout contract:
// extra starts at or after parentSize, naturally aligned, totalSize >= parentSize.
inline LateBindStatus validate_late_instance_layout(uint32_t parentSize, uint32_t extraOffset,
                                                    uint32_t totalSize) {
    if (parentSize == 0u || (parentSize & 7u) != 0u) return LateBindStatus::kLayoutInvalid;
    if (extraOffset < parentSize || (extraOffset & 7u) != 0u) return LateBindStatus::kLayoutInvalid;
    if (totalSize < extraOffset || totalSize < parentSize) return LateBindStatus::kLayoutInvalid;
    return LateBindStatus::kOk;
}

// Dynamically measure live parent vtable length up to the trailing zero terminator.
inline LateBindStatus measure_vtable_slots(const uintptr_t *liveVtWithHdr,
                                           uint32_t minSlots,
                                           uint32_t maxSlots,
                                           uint32_t &outNSlots) {
    outNSlots = 0u;
    if (!liveVtWithHdr || maxSlots == 0u || maxSlots > kMaxVtableSlots || minSlots > maxSlots) {
        return LateBindStatus::kInvalidHeader;
    }
    if (liveVtWithHdr[0] != 0u || liveVtWithHdr[1] != 0u) {
        return LateBindStatus::kVtableBadHeader;
    }
    const uintptr_t *slots = liveVtWithHdr + kVtableHeaderPtrs;
    for (uint32_t i = 0u; i <= maxSlots; ++i) {
        if (slots[i] == 0u) {
            if (i < minSlots) return LateBindStatus::kVtableSlotNull;
            outNSlots = i;
            return LateBindStatus::kOk;
        }
        if (!is_canonical_kernel_addr(static_cast<uint64_t>(slots[i]))) {
            return LateBindStatus::kNonCanonicalAddress;
        }
    }
    return LateBindStatus::kVtableNotTerminated;
}

// Discover every slot in [0..nslots) pointing to ___cxa_pure_virtual.
inline LateBindStatus discover_pure_virtual_slots(const uintptr_t *liveVtWithHdr,
                                                  uint32_t nslots,
                                                  uintptr_t pureVirtualAddr,
                                                  uint16_t *outSlots,
                                                  uint32_t maxOut,
                                                  uint32_t &outCount) {
    outCount = 0u;
    if (!liveVtWithHdr || !outSlots || nslots == 0u || nslots > kMaxVtableSlots || pureVirtualAddr == 0u) {
        return LateBindStatus::kInvalidHeader;
    }
    const uintptr_t *slots = liveVtWithHdr + kVtableHeaderPtrs;
    for (uint32_t i = 0u; i < nslots; ++i) {
        if (slots[i] == pureVirtualAddr) {
            if (outCount >= maxOut) return LateBindStatus::kVtablePureMismatch;
            outSlots[outCount++] = static_cast<uint16_t>(i);
        }
    }
    return LateBindStatus::kOk;
}

struct VtableSymbolSlotQuery {
    const char *name { nullptr };
    uint16_t    slot { 0u };
    bool        found { false };
};

// Resolve mangled C++ virtual method names in LC_SYMTAB to exact vtable slot indices.
inline LateBindStatus resolve_vtable_slots_from_symtab(const uint8_t *nlistBuf, uint32_t nsyms,
                                                       const uint8_t *strBuf, uint32_t strsize,
                                                       uint64_t slide,
                                                       const uintptr_t *liveVtWithHdr, uint32_t nslots,
                                                       VtableSymbolSlotQuery *queries, uint32_t nQueries) {
    if (!nlistBuf || !strBuf || !liveVtWithHdr || !queries || nQueries == 0u ||
        nslots == 0u || nslots > kMaxVtableSlots || nQueries > 32u) {
        return LateBindStatus::kInvalidHeader;
    }
    SymbolQuery symQ[32] {};
    for (uint32_t q = 0u; q < nQueries; ++q) {
        queries[q].slot = 0u;
        queries[q].found = false;
        symQ[q] = { queries[q].name, 0ULL, false };
    }
    const LateBindStatus st = resolve_symtab_queries(nlistBuf, nsyms, strBuf, strsize, symQ, nQueries);
    if (st != LateBindStatus::kOk) return st;

    const uintptr_t *slots = liveVtWithHdr + kVtableHeaderPtrs;
    for (uint32_t q = 0u; q < nQueries; ++q) {
        const uint64_t liveTarget = symQ[q].diskAddr + slide;
        uint32_t matches = 0u;
        uint16_t matchedSlot = 0u;
        for (uint32_t s = 0u; s < nslots; ++s) {
            if (static_cast<uint64_t>(slots[s]) == liveTarget) {
                matchedSlot = static_cast<uint16_t>(s);
                ++matches;
            }
        }
        if (matches != 1u) return LateBindStatus::kVtableSlotMismatch;
        queries[q].slot = matchedSlot;
        queries[q].found = true;
    }
    return LateBindStatus::kOk;
}

struct PrimaryFbResolvedLayout {
    uint32_t         classSize            { 0u };
    uint32_t         nslots               { 0u };
    bool             fromDynamicResolver  { false };
    bool             hasMatchedBuild      { false };
    MacOSBuildId     matchedBuild         {};
    PrimaryFbSlotMap slots                {};
    uint16_t         pureSlots[kIOFramebufferPureCount] {};
    uint16_t         convertCursorSlot    { kInvalidVtableSlot };
    bool             hasConvertCursorSlot { false };
};

// Resolve IOFramebuffer's live vtable layout dynamically via LC_SYMTAB symbol-to-slot
// matching across any macOS 26.x build, proving any inherited IOService slots against
// live __ZTV9IOService (kpi.iokit) and failing closed on any unresolved/unproven slot.
// Falls back to the verified multi-build table (25G83, 25G332) only when symtab is absent.
inline LateBindStatus resolve_ioframebuffer_layout(const uint8_t *nlistBuf, uint32_t nsyms,
                                                   const uint8_t *strBuf, uint32_t strsize,
                                                   uint64_t slide,
                                                   const uintptr_t *liveVtWithHdr,
                                                   uint32_t liveClassSize,
                                                   uintptr_t pureVirtualAddr,
                                                   PrimaryFbResolvedLayout &out,
                                                   const uintptr_t *ioServiceVtWithHdr = nullptr) {
    out = PrimaryFbResolvedLayout {};
    if (liveClassSize < kIOFramebufferMinClassSize ||
        liveClassSize > kIOFramebufferMaxClassSize ||
        (liveClassSize & 7u) != 0u) {
        return LateBindStatus::kClassSizeMismatch;
    }

    uint32_t measuredSlots = 0u;
    LateBindStatus st = measure_vtable_slots(liveVtWithHdr, kIOFramebufferMinSlots, kMaxVtableSlots, measuredSlots);
    if (st != LateBindStatus::kOk) return st;

    uint16_t foundPure[kIOFramebufferPureCount] {};
    uint32_t pureCount = 0u;
    st = discover_pure_virtual_slots(liveVtWithHdr, measuredSlots, pureVirtualAddr,
                                     foundPure, kIOFramebufferPureCount, pureCount);
    if (st != LateBindStatus::kOk || pureCount != kIOFramebufferPureCount) {
        return LateBindStatus::kVtablePureMismatch;
    }

    // 1. Primary path: dynamic LC_SYMTAB symbol-to-slot resolution (handles shifted macOS 26.x builds).
    // IOFramebuffer concrete methods MUST resolve by exact symbol (fail closed on miss).
    // Inherited IOService methods (e.g. IOService::probe) are admitted ONLY when proven equal
    // to live __ZTV9IOService at the exact candidate slot; blind structural slot guessing is forbidden.
    if (nlistBuf && strBuf && nsyms > 0u && strsize > 0u) {
        VtableSymbolSlotQuery sq[7] = {
            { kSymIOFramebufferD1,               0u, false },
            { kSymIOFramebufferD0,               0u, false },
            { kSymIOFramebufferGetMetaClass,     0u, false },
            { kSymIOFramebufferStart,            0u, false },
            { kSymIOFramebufferGetVRAMRange,     0u, false },
            { kSymIOFramebufferEnableController, 0u, false },
            { kSymIOFramebufferSetDisplayMode,   0u, false },
        };
        if (resolve_vtable_slots_from_symtab(nlistBuf, nsyms, strBuf, strsize, slide,
                                             liveVtWithHdr, measuredSlots, sq, 7u) == LateBindStatus::kOk) {
            const uint16_t d1 = sq[0].slot;
            const uint16_t d0 = sq[1].slot;
            const uint16_t gmc = sq[2].slot;
            const uint16_t start = sq[3].slot;
            const uint16_t getVram = sq[4].slot;
            const uint16_t enableCtl = sq[5].slot;
            const uint16_t setMode = sq[6].slot;

            if (d1 != 0u || d0 != 1u || start == 0u || getVram < 6u ||
                enableCtl != static_cast<uint16_t>(getVram + 1u) ||
                setMode != static_cast<uint16_t>(enableCtl + 8u)) {
                return LateBindStatus::kVtableSlotMismatch;
            }
            const uint16_t expectedPure[kIOFramebufferPureCount] = {
                static_cast<uint16_t>(getVram - 1u),
                static_cast<uint16_t>(enableCtl + 1u),
                static_cast<uint16_t>(enableCtl + 2u),
                static_cast<uint16_t>(enableCtl + 3u),
                static_cast<uint16_t>(enableCtl + 4u),
                static_cast<uint16_t>(enableCtl + 5u),
                static_cast<uint16_t>(enableCtl + 6u),
                static_cast<uint16_t>(enableCtl + 7u),
            };
            for (uint32_t i = 0u; i < kIOFramebufferPureCount; ++i) {
                if (foundPure[i] != expectedPure[i]) return LateBindStatus::kVtablePureMismatch;
                out.pureSlots[i] = expectedPure[i];
            }

            uint32_t ioServiceNSlots = 0u;
            const bool haveIoServiceVt =
                (ioServiceVtWithHdr != nullptr) &&
                (measure_vtable_slots(ioServiceVtWithHdr, 100u, kMaxVtableSlots, ioServiceNSlots) == LateBindStatus::kOk);
            const uintptr_t *fbSlots = liveVtWithHdr + kVtableHeaderPtrs;
            const uintptr_t *svcSlots = haveIoServiceVt ? (ioServiceVtWithHdr + kVtableHeaderPtrs) : nullptr;

            // Concrete IOFramebuffer method: exact symbol resolution only (fail closed on miss).
            auto resolveFbMethod = [&](const char *sym, uint16_t &dst) -> bool {
                VtableSymbolSlotQuery oq[1] = { { sym, 0u, false } };
                if (resolve_vtable_slots_from_symtab(
                        nlistBuf, nsyms, strBuf, strsize, slide, liveVtWithHdr, measuredSlots, oq, 1u) != LateBindStatus::kOk) {
                    return false;
                }
                dst = oq[0].slot;
                return true;
            };

            // IOService-inherited or overridden method: accept exact symbol, OR prove
            // liveFbVt[slot] == __ZTV9IOService[slot] (fail closed otherwise).
            auto resolveInherited = [&](const char *sym, int32_t candidateSlot, uint16_t &dst) -> bool {
                VtableSymbolSlotQuery oq[1] = { { sym, 0u, false } };
                const LateBindStatus ost = resolve_vtable_slots_from_symtab(
                    nlistBuf, nsyms, strBuf, strsize, slide, liveVtWithHdr, measuredSlots, oq, 1u);
                if (ost == LateBindStatus::kOk) {
                    dst = oq[0].slot;
                    return true;
                }
                if (ost != LateBindStatus::kMissingSymbol) return false;
                if (!haveIoServiceVt || candidateSlot < 0) return false;
                const uint32_t idx = static_cast<uint32_t>(candidateSlot);
                if (idx >= measuredSlots || idx >= ioServiceNSlots) return false;
                if (fbSlots[idx] == 0u || fbSlots[idx] != svcSlots[idx]) return false;
                dst = static_cast<uint16_t>(idx);
                return true;
            };

            const int32_t svcShift = static_cast<int32_t>(start) - static_cast<int32_t>(kPrimaryFbSlotStart);

            PrimaryFbSlotMap m {};
            m.d1                  = d1;
            m.d0                  = d0;
            m.getMetaClass        = gmc;
            m.start               = start;
            m.getApertureRange    = expectedPure[0];
            m.getVRAMRange        = getVram;
            m.enableController    = enableCtl;
            m.getPixelFormats     = expectedPure[1];
            m.getDisplayModeCount = expectedPure[2];
            m.getDisplayModes     = expectedPure[3];
            m.getInfoForMode      = expectedPure[4];
            m.getPixelFmtsForMode = expectedPure[5];
            m.getPixelInfo        = expectedPure[6];
            m.getCurrentMode      = expectedPure[7];
            m.setDisplayMode      = setMode;

            if (!resolveInherited(kSymIOFramebufferFree, static_cast<int32_t>(kPrimaryFbSlotFree), m.free) ||
                !resolveInherited(kSymIOFramebufferSetProperties, static_cast<int32_t>(kPrimaryFbSlotSetProperties) + svcShift, m.setProperties) ||
                !resolveInherited(kSymIOFramebufferProbe, static_cast<int32_t>(start) - 1, m.probe) ||
                !resolveInherited(kSymIOFramebufferStop, static_cast<int32_t>(start) + 1, m.stop) ||
                !resolveInherited(kSymIOFramebufferMessage, static_cast<int32_t>(kPrimaryFbSlotMessage) + svcShift, m.message) ||
                !resolveFbMethod(kSymIOFramebufferDoI2CRequest, m.doI2CRequest) ||
                !resolveFbMethod(kSymIOFramebufferSetGammaTable5, m.setGammaTable5) ||
                !resolveFbMethod(kSymIOFramebufferIsConsoleDevice, m.isConsoleDevice) ||
                !resolveFbMethod(kSymIOFramebufferGetStartupMode, m.getStartupMode) ||
                !resolveFbMethod(kSymIOFramebufferSetCLUT, m.setCLUTWithEntries) ||
                !resolveFbMethod(kSymIOFramebufferSetGammaTable4, m.setGammaTable4) ||
                !resolveFbMethod(kSymIOFramebufferSetAttribute, m.setAttribute) ||
                !resolveFbMethod(kSymIOFramebufferGetAttribute, m.getAttribute) ||
                !resolveFbMethod(kSymIOFramebufferGetTimingInfo, m.getTimingInfo) ||
                !resolveFbMethod(kSymIOFramebufferValidateTiming, m.validateTiming) ||
                !resolveFbMethod(kSymIOFramebufferSetDetailedTimings, m.setDetailedTimings) ||
                !resolveFbMethod(kSymIOFramebufferGetConnectionCount, m.getConnectionCount) ||
                !resolveFbMethod(kSymIOFramebufferSetAttrForConn, m.setAttrForConn) ||
                !resolveFbMethod(kSymIOFramebufferGetAttrForConn, m.getAttrForConn) ||
                !resolveFbMethod(kSymIOFramebufferSetCursorImage, m.setCursorImage) ||
                !resolveFbMethod(kSymIOFramebufferSetCursorState, m.setCursorState) ||
                !resolveFbMethod(kSymIOFramebufferHasDDCConnect, m.hasDDCConnect) ||
                !resolveFbMethod(kSymIOFramebufferGetDDCBlock, m.getDDCBlock) ||
                !resolveFbMethod(kSymIOFramebufferRegisterInterrupt, m.registerInterrupt) ||
                !resolveFbMethod(kSymIOFramebufferUnregisterInterrupt, m.unregisterInterrupt) ||
                !resolveFbMethod(kSymIOFramebufferSetInterruptState, m.setInterruptState)) {
                return LateBindStatus::kVtableSlotMismatch;
            }

            // Resolve IOFramebuffer::convertCursorImage explicitly by symbol/vtable
            // lookup (never setCursorImage - 1 guesswork); fail closed if absent.
            VtableSymbolSlotQuery ccq[1] = { { kSymIOFramebufferConvertCursor, 0u, false } };
            if (resolve_vtable_slots_from_symtab(nlistBuf, nsyms, strBuf, strsize, slide,
                                                 liveVtWithHdr, measuredSlots, ccq, 1u) == LateBindStatus::kOk &&
                ccq[0].slot < measuredSlots) {
                out.convertCursorSlot = ccq[0].slot;
                out.hasConvertCursorSlot = true;
            } else {
                out.convertCursorSlot = kInvalidVtableSlot;
                out.hasConvertCursorSlot = false;
            }

            out.classSize = liveClassSize;
            out.nslots = measuredSlots;
            out.fromDynamicResolver = true;
            out.hasMatchedBuild = false;
            out.matchedBuild = MacOSBuildId {};
            out.slots = m;
            return LateBindStatus::kOk;
        }
    }

    // 2. Fallback path: match verified multi-build layout table (25G83, 25G332) with exact pure-slot proof.
    for (uint32_t i = 0u; i < kVerifiedIOFramebufferLayoutCount; ++i) {
        const IOFramebufferBuildLayout &lay = kVerifiedIOFramebufferLayouts[i];
        if (lay.classSize != liveClassSize || lay.nslots != measuredSlots) continue;
        const uint16_t tablePure[kIOFramebufferPureCount] = {
            lay.slots.getApertureRange,
            lay.slots.getPixelFormats,
            lay.slots.getDisplayModeCount,
            lay.slots.getDisplayModes,
            lay.slots.getInfoForMode,
            lay.slots.getPixelFmtsForMode,
            lay.slots.getPixelInfo,
            lay.slots.getCurrentMode,
        };
        bool pureMatch = true;
        for (uint32_t p = 0u; p < kIOFramebufferPureCount; ++p) {
            if (foundPure[p] != tablePure[p]) { pureMatch = false; break; }
        }
        if (!pureMatch) continue;

        out.classSize = lay.classSize;
        out.nslots = lay.nslots;
        out.fromDynamicResolver = false;
        out.hasMatchedBuild = true;
        out.matchedBuild = lay.build;
        out.slots = lay.slots;
        out.convertCursorSlot = kPrimaryFbSlotConvertCursor;
        out.hasConvertCursorSlot = (kPrimaryFbSlotConvertCursor < lay.nslots);
        for (uint32_t p = 0u; p < kIOFramebufferPureCount; ++p) out.pureSlots[p] = tablePure[p];
        return LateBindStatus::kOk;
    }

    return LateBindStatus::kVtableSlotMismatch;
}

struct IOI2CResolvedLayout {
    uint32_t classSize    { 0u };
    uint32_t nslots       { 0u };
    uint16_t d1           { 0u };
    uint16_t d0           { 1u };
    uint16_t getMetaClass { 7u };
    uint16_t stop         { 185u };
    uint16_t startIO      { 0u };
};

// Resolve IOI2CInterface's live vtable layout dynamically (startIO is its sole pure-virtual slot).
inline LateBindStatus resolve_ioi2cinterface_layout(const uintptr_t *liveVtWithHdr,
                                                    uint32_t liveClassSize,
                                                    uintptr_t pureVirtualAddr,
                                                    uint16_t ioServiceStopSlot,
                                                    IOI2CResolvedLayout &out) {
    out = IOI2CResolvedLayout {};
    if (liveClassSize < 0x88u || liveClassSize > 512u || (liveClassSize & 7u) != 0u) {
        return LateBindStatus::kClassSizeMismatch;
    }
    uint32_t measuredSlots = 0u;
    LateBindStatus st = measure_vtable_slots(liveVtWithHdr, 250u, kMaxVtableSlots, measuredSlots);
    if (st != LateBindStatus::kOk) return st;

    uint16_t foundPure[2] {};
    uint32_t pureCount = 0u;
    st = discover_pure_virtual_slots(liveVtWithHdr, measuredSlots, pureVirtualAddr, foundPure, 2u, pureCount);
    if (st != LateBindStatus::kOk || pureCount != 1u) {
        return LateBindStatus::kVtablePureMismatch;
    }
    if (ioServiceStopSlot == 0u || ioServiceStopSlot >= measuredSlots || foundPure[0] == ioServiceStopSlot) {
        return LateBindStatus::kVtableSlotMismatch;
    }
    out.classSize    = liveClassSize;
    out.nslots       = measuredSlots;
    out.d1           = 0u;
    out.d0           = 1u;
    out.getMetaClass = 7u;
    out.stop         = ioServiceStopSlot;
    out.startIO      = foundPure[0];
    return LateBindStatus::kOk;
}

constexpr uint32_t kIODisplayParamHandlerPureCount     = 4u;
constexpr uint32_t kIODisplayParamHandlerOverrideCount = 8u;

struct IODisplayParamHandlerResolvedLayout {
    uint32_t classSize    { 0u };
    uint32_t nslots       { 0u };
    uint16_t d1           { 0u };
    uint16_t d0           { 1u };
    uint16_t getMetaClass { 7u };
    uint16_t stop         { 185u };
    uint16_t setDisplay   { 0u };
    uint16_t doIntegerSet { 0u };
    uint16_t doDataSet    { 0u };
    uint16_t doUpdate     { 0u };
};

// Resolve IODisplayParameterHandler's live vtable layout dynamically: its four contiguous
// pure-virtual slots are setDisplay, doIntegerSet, doDataSet, and doUpdate in ABI order.
inline LateBindStatus resolve_iodisplay_param_handler_layout(const uintptr_t *liveVtWithHdr,
                                                             uint32_t liveClassSize,
                                                             uintptr_t pureVirtualAddr,
                                                             uint16_t ioServiceStopSlot,
                                                             IODisplayParamHandlerResolvedLayout &out) {
    out = IODisplayParamHandlerResolvedLayout {};
    if (liveClassSize < 0x88u || liveClassSize > 512u || (liveClassSize & 7u) != 0u) {
        return LateBindStatus::kClassSizeMismatch;
    }
    uint32_t measuredSlots = 0u;
    LateBindStatus st = measure_vtable_slots(liveVtWithHdr, 250u, kMaxVtableSlots, measuredSlots);
    if (st != LateBindStatus::kOk) return st;

    uint16_t foundPure[kIODisplayParamHandlerPureCount + 1u] {};
    uint32_t pureCount = 0u;
    st = discover_pure_virtual_slots(liveVtWithHdr, measuredSlots, pureVirtualAddr,
                                     foundPure, kIODisplayParamHandlerPureCount + 1u, pureCount);
    if (st != LateBindStatus::kOk || pureCount != kIODisplayParamHandlerPureCount) {
        return LateBindStatus::kVtablePureMismatch;
    }
    if (foundPure[1] != static_cast<uint16_t>(foundPure[0] + 1u) ||
        foundPure[2] != static_cast<uint16_t>(foundPure[0] + 2u) ||
        foundPure[3] != static_cast<uint16_t>(foundPure[0] + 3u)) {
        return LateBindStatus::kVtablePureMismatch;
    }
    if (ioServiceStopSlot <= 7u || ioServiceStopSlot >= foundPure[0] || ioServiceStopSlot >= measuredSlots) {
        return LateBindStatus::kVtableSlotMismatch;
    }

    out.classSize    = liveClassSize;
    out.nslots       = measuredSlots;
    out.d1           = 0u;
    out.d0           = 1u;
    out.getMetaClass = 7u;
    out.stop         = ioServiceStopSlot;
    out.setDisplay   = foundPure[0];
    out.doIntegerSet = foundPure[1];
    out.doDataSet    = foundPure[2];
    out.doUpdate     = foundPure[3];
    return LateBindStatus::kOk;
}

// Optional DDC/brightness feature tier resolved independently from core IOFramebuffer
// so macOS point-update symbol renames in IOI2CInterface / IODisplayParameterHandler /
// IODisplay keys disable DDC cleanly without kicking PrimaryFB back to VESA.
constexpr uint32_t kOptionalDdcKeyCount = 7u;

struct OptionalDdcSymbols {
    uint64_t i2cMeta        { 0ULL };
    uint64_t i2cVtable      { 0ULL };
    uint64_t i2cC2          { 0ULL };
    uint64_t i2cD2          { 0ULL };
    uint64_t i2cRegisterI2C { 0ULL };
    uint64_t paramMeta      { 0ULL };
    uint64_t paramVtable    { 0ULL };
    uint64_t paramC2        { 0ULL };
    uint64_t paramD2        { 0ULL };
    uint64_t dispAddParam   { 0ULL };
    uint64_t dispSetParam   { 0ULL };
    uint64_t displayKeys[kOptionalDdcKeyCount] {};
    bool     complete       { false };
};

inline bool resolve_optional_ddc_symbols(const uint8_t *nlistBuf, uint32_t nsyms,
                                         const uint8_t *strBuf, uint32_t strsize,
                                         OptionalDdcSymbols &out) {
    out = OptionalDdcSymbols {};
    SymbolQuery ddcQ[18] = {
        { kSymIOI2CInterfaceMeta,           0ULL, false },
        { kSymIOI2CInterfaceVtable,         0ULL, false },
        { kSymIOI2CInterfaceC2,             0ULL, false },
        { kSymIOI2CInterfaceD2,             0ULL, false },
        { kSymIOI2CInterfaceRegisterI2C,    0ULL, false },
        { kSymIODisplayParamHandlerMeta,    0ULL, false },
        { kSymIODisplayParamHandlerVtable,  0ULL, false },
        { kSymIODisplayParamHandlerC2,      0ULL, false },
        { kSymIODisplayParamHandlerD2,      0ULL, false },
        { kSymIODisplayAddParameter,        0ULL, false },
        { kSymIODisplaySetParameter,        0ULL, false },
        { kSymIODisplayParametersKey,       0ULL, false },
        { kSymIODisplayBrightnessKey,       0ULL, false },
        { kSymIODisplayContrastKey,         0ULL, false },
        { kSymIODisplaySpeakerVolumeKey,    0ULL, false },
        { kSymIODisplayAudioMuteKey,        0ULL, false },
        { kSymIODisplayParametersCommitKey, 0ULL, false },
        { kSymIODisplayCapabilityStringKey, 0ULL, false },
    };
    if (resolve_symtab_queries(nlistBuf, nsyms, strBuf, strsize, ddcQ, 18u) != LateBindStatus::kOk) {
        return false;
    }
    out.i2cMeta        = ddcQ[0].diskAddr;
    out.i2cVtable      = ddcQ[1].diskAddr;
    out.i2cC2          = ddcQ[2].diskAddr;
    out.i2cD2          = ddcQ[3].diskAddr;
    out.i2cRegisterI2C = ddcQ[4].diskAddr;
    out.paramMeta      = ddcQ[5].diskAddr;
    out.paramVtable    = ddcQ[6].diskAddr;
    out.paramC2        = ddcQ[7].diskAddr;
    out.paramD2        = ddcQ[8].diskAddr;
    out.dispAddParam   = ddcQ[9].diskAddr;
    out.dispSetParam   = ddcQ[10].diskAddr;
    for (uint32_t i = 0u; i < kOptionalDdcKeyCount; ++i) {
        out.displayKeys[i] = ddcQ[11u + i].diskAddr;
    }
    out.complete = true;
    return true;
}

// Per-PCI-device BootKC framebuffer hold tracker.
// Allows early decline/failure on one GPU (e.g. secondary RDNA4 GPU, watchdog park,
// kicker silicon, or BAR failure) to yield cleanly to VESA fallback without disrupting
// another admitted GPU's hold.
constexpr uint32_t kMaxBootFbHoldSlots = 16u;

struct BootFbHoldTracker {
    bool     globalReleased { false };
    uint32_t releasedCount  { 0u };
    uint64_t releasedKeys[kMaxBootFbHoldSlots] {};

    void reset() {
        globalReleased = false;
        releasedCount = 0u;
        for (uint32_t i = 0u; i < kMaxBootFbHoldSlots; ++i) releasedKeys[i] = 0u;
    }

    void release_global() {
        globalReleased = true;
    }

    bool release_pci(uint64_t pciKey) {
        if (pciKey == 0u) return false;
        for (uint32_t i = 0u; i < releasedCount; ++i) {
            if (releasedKeys[i] == pciKey) return true;
        }
        if (releasedCount < kMaxBootFbHoldSlots) {
            releasedKeys[releasedCount++] = pciKey;
            return true;
        }
        // Fail open to VESA recovery rather than leaving an unreleasable hold.
        globalReleased = true;
        return true;
    }

    bool is_released(uint64_t pciKey, bool armed) const {
        if (globalReleased || armed) return true;
        if (pciKey == 0u) return false;
        for (uint32_t i = 0u; i < releasedCount; ++i) {
            if (releasedKeys[i] == pciKey) return true;
        }
        return false;
    }
};

} // namespace garnet_latebind
