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

// Mangled C++ ABI symbols required from IOGraphicsFamily for late-bound primary framebuffer.
constexpr char kSymIOFramebufferMeta[]             = "__ZN13IOFramebuffer10gMetaClassE";
constexpr char kSymIOFramebufferVtable[]           = "__ZTV13IOFramebuffer";
constexpr char kSymIOFramebufferC2[]               = "__ZN13IOFramebufferC2EPK11OSMetaClass";
constexpr char kSymIOFramebufferD2[]               = "__ZN13IOFramebufferD2Ev";
constexpr char kSymIOFramebufferHandleEvent[]      = "__ZN13IOFramebuffer11handleEventEiPv";
constexpr char kSymIOFramebufferD1[]               = "__ZN13IOFramebufferD1Ev";
constexpr char kSymIOFramebufferD0[]               = "__ZN13IOFramebufferD0Ev";
constexpr char kSymIOFramebufferGetMetaClass[]     = "__ZNK13IOFramebuffer12getMetaClassEv";
constexpr char kSymIOFramebufferProbe[]            = "__ZN13IOFramebuffer5probeEP9IOServicePi";
constexpr char kSymIOFramebufferStart[]            = "__ZN13IOFramebuffer5startEP9IOService";
constexpr char kSymIOFramebufferGetVRAMRange[]     = "__ZN13IOFramebuffer12getVRAMRangeEv";
constexpr char kSymIOFramebufferEnableController[] = "__ZN13IOFramebuffer16enableControllerEv";
constexpr char kSymIOFramebufferSetDisplayMode[]   = "__ZN13IOFramebuffer14setDisplayModeEii";

// Anchor symbol from IOAcceleratorFamily2 for dual-anchor KASLR slide proof.
constexpr char kSymIOGraphicsAccel2Meta[]          = "__ZN22IOGraphicsAccelerator210gMetaClassE";

// Verified baseline slot indices for macOS 26.x fallback table (25G83 / 25G332).
constexpr uint16_t kPrimaryFbSlotD1                   = 0u;
constexpr uint16_t kPrimaryFbSlotD0                   = 1u;
constexpr uint16_t kPrimaryFbSlotGetMetaClass         = 7u;
constexpr uint16_t kPrimaryFbSlotFree                 = 18u;
constexpr uint16_t kPrimaryFbSlotSetProperties        = 90u;
constexpr uint16_t kPrimaryFbSlotProbe                = 183u;
constexpr uint16_t kPrimaryFbSlotStart                = 184u;
constexpr uint16_t kPrimaryFbSlotStop                 = 185u;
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
constexpr uint16_t kPrimaryFbSlotSetAttribute         = 325u;
constexpr uint16_t kPrimaryFbSlotGetAttribute         = 326u;
constexpr uint16_t kPrimaryFbSlotGetTimingInfo        = 327u;
constexpr uint16_t kPrimaryFbSlotValidateTiming       = 328u;
constexpr uint16_t kPrimaryFbSlotSetDetailedTimings   = 329u;
constexpr uint16_t kPrimaryFbSlotGetConnectionCount   = 330u;
constexpr uint16_t kPrimaryFbSlotSetAttrForConn       = 331u;
constexpr uint16_t kPrimaryFbSlotGetAttrForConn       = 332u;
constexpr uint16_t kPrimaryFbSlotHasDDCConnect        = 344u;
constexpr uint16_t kPrimaryFbSlotGetDDCBlock          = 345u;
constexpr uint16_t kPrimaryFbSlotRegisterInterrupt    = 346u;
constexpr uint16_t kPrimaryFbSlotUnregisterInterrupt  = 347u;
constexpr uint16_t kPrimaryFbSlotSetInterruptState    = 348u;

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
    uint16_t probe;
    uint16_t start;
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
    kPrimaryFbSlotProbe,
    kPrimaryFbSlotStart,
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
constexpr uint32_t kDeferredTimeoutMs    = 45000u;
constexpr uint32_t kRetryPollMs          = 500u;
constexpr uint32_t kDemandLoadIntervalMs = 2000u;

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
                    if (fileoff + 32ULL > fileSize || !is_canonical_kernel_addr(vmaddr)) {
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
                if (vmsize > 0ULL && is_canonical_kernel_addr(vmaddr)) {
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
        if (strx >= strsize || !is_canonical_kernel_addr(nval)) continue;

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
    if (!is_canonical_kernel_addr(liveGfxMeta) || !is_canonical_kernel_addr(diskGfxMeta) ||
        !is_canonical_kernel_addr(liveAccMeta) || !is_canonical_kernel_addr(diskAccMeta)) {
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
    if (!is_canonical_kernel_addr(liveMeta) || !is_canonical_kernel_addr(diskMeta)) {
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
// the owning fileset's slid __TEXT range and starts with standard x86_64 frame prologue (55 48 89 E5).
inline LateBindStatus verify_x86_64_prologue(const uint8_t bytes[4], uint64_t liveAddr,
                                             uint64_t textLo, uint64_t textHi) {
    if (!bytes || !is_canonical_kernel_addr(liveAddr)) return LateBindStatus::kNonCanonicalAddress;
    if (textHi <= textLo || liveAddr < textLo || liveAddr >= textHi) {
        return LateBindStatus::kPrologueOutsideText;
    }
    const bool movRbpRsp =
        (bytes[2] == 0x89u && bytes[3] == 0xE5u) ||
        (bytes[2] == 0x8Bu && bytes[3] == 0xECu);
    if (bytes[0] != 0x55u || bytes[1] != 0x48u || !movRbpRsp) {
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
    uint32_t         classSize           { 0u };
    uint32_t         nslots              { 0u };
    bool             fromDynamicResolver { false };
    bool             hasMatchedBuild     { false };
    MacOSBuildId     matchedBuild        {};
    PrimaryFbSlotMap slots               {};
    uint16_t         pureSlots[kIOFramebufferPureCount] {};
};

// Resolve IOFramebuffer's live vtable layout dynamically via LC_SYMTAB symbol-to-slot
// matching across any macOS 26.x build, falling back to the verified multi-build table
// (25G83, 25G332) if method symbols are absent, and failing closed otherwise.
inline LateBindStatus resolve_ioframebuffer_layout(const uint8_t *nlistBuf, uint32_t nsyms,
                                                   const uint8_t *strBuf, uint32_t strsize,
                                                   uint64_t slide,
                                                   const uintptr_t *liveVtWithHdr,
                                                   uint32_t liveClassSize,
                                                   uintptr_t pureVirtualAddr,
                                                   PrimaryFbResolvedLayout &out) {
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
    if (nlistBuf && strBuf && nsyms > 0u && strsize > 0u) {
        VtableSymbolSlotQuery sq[8] = {
            { kSymIOFramebufferD1,               0u, false },
            { kSymIOFramebufferD0,               0u, false },
            { kSymIOFramebufferGetMetaClass,     0u, false },
            { kSymIOFramebufferProbe,            0u, false },
            { kSymIOFramebufferStart,            0u, false },
            { kSymIOFramebufferGetVRAMRange,     0u, false },
            { kSymIOFramebufferEnableController, 0u, false },
            { kSymIOFramebufferSetDisplayMode,   0u, false },
        };
        if (resolve_vtable_slots_from_symtab(nlistBuf, nsyms, strBuf, strsize, slide,
                                             liveVtWithHdr, measuredSlots, sq, 8u) == LateBindStatus::kOk) {
            const uint16_t d1 = sq[0].slot;
            const uint16_t d0 = sq[1].slot;
            const uint16_t gmc = sq[2].slot;
            const uint16_t probe = sq[3].slot;
            const uint16_t start = sq[4].slot;
            const uint16_t getVram = sq[5].slot;
            const uint16_t enableCtl = sq[6].slot;
            const uint16_t setMode = sq[7].slot;

            // Verify IOFramebuffer structural invariants around the 8 pure virtual slots:
            // getApertureRange == getVRAMRange - 1, enableController == getVRAMRange + 1,
            // and the remaining 7 pure virtuals are contiguous between enableController and setDisplayMode.
            if (d1 != 0u || d0 != 1u || getVram == 0u ||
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

            out.classSize = liveClassSize;
            out.nslots = measuredSlots;
            out.fromDynamicResolver = true;
            out.hasMatchedBuild = false;
            out.matchedBuild = MacOSBuildId {};
            out.slots.d1                  = d1;
            out.slots.d0                  = d0;
            out.slots.getMetaClass        = gmc;
            out.slots.probe               = probe;
            out.slots.start               = start;
            out.slots.getApertureRange    = expectedPure[0];
            out.slots.getVRAMRange        = getVram;
            out.slots.enableController    = enableCtl;
            out.slots.getPixelFormats     = expectedPure[1];
            out.slots.getDisplayModeCount = expectedPure[2];
            out.slots.getDisplayModes     = expectedPure[3];
            out.slots.getInfoForMode      = expectedPure[4];
            out.slots.getPixelFmtsForMode = expectedPure[5];
            out.slots.getPixelInfo        = expectedPure[6];
            out.slots.getCurrentMode      = expectedPure[7];
            out.slots.setDisplayMode      = setMode;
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
        for (uint32_t p = 0u; p < kIOFramebufferPureCount; ++p) out.pureSlots[p] = tablePure[p];
        return LateBindStatus::kOk;
    }

    return LateBindStatus::kVtableSlotMismatch;
}

} // namespace garnet_latebind
