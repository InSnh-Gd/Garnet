//
//  syskc_latebind_pure.h — Freestanding pure-integer SystemKernelExtensions.kc
//  MH_FILESET parser, dual-anchor KASLR slide / live LC_UUID proof, parent
//  vtable structural gate, and runtime vtable synthesizer for BootKC late-binding.
//
//  Freestanding integer-only header (no IOKit, FP/SIMD, or heap allocation).
//  Compiled into Garnet.kext (GARNET_BOOTKC_LATEBIND=1) and host ASan/UBSan tests.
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

// IOFramebuffer structural constants on macOS 26.x x86_64 (verified against SDK & SystemKC).
constexpr uint32_t kIOFramebufferClassSize = 464u;
constexpr uint32_t kIOFramebufferNSlots    = 350u;

// Mangled C++ ABI symbols required from IOGraphicsFamily for late-bound primary framebuffer.
constexpr char kSymIOFramebufferMeta[]        = "__ZN13IOFramebuffer10gMetaClassE";
constexpr char kSymIOFramebufferVtable[]      = "__ZTV13IOFramebuffer";
constexpr char kSymIOFramebufferC2[]          = "__ZN13IOFramebufferC2EPK11OSMetaClass";
constexpr char kSymIOFramebufferD2[]          = "__ZN13IOFramebufferD2Ev";
constexpr char kSymIOFramebufferHandleEvent[] = "__ZN13IOFramebuffer11handleEventEiPv";

// Anchor symbol from IOAcceleratorFamily2 for dual-anchor KASLR slide proof.
constexpr char kSymIOGraphicsAccel2Meta[]     = "__ZN22IOGraphicsAccelerator210gMetaClassE";

// Exact vtable slot indices overridden by AMDGarnetPrimaryFramebuffer on IOFramebuffer.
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

// Exact 8 pure-virtual slots on IOFramebuffer (verified against macOS 26.x SDK & leaves.py).
constexpr uint32_t kIOFramebufferPureCount = 8u;
constexpr uint16_t kIOFramebufferPureSlots[kIOFramebufferPureCount] = {
    kPrimaryFbSlotGetApertureRange,    // 309
    kPrimaryFbSlotGetPixelFormats,     // 312
    kPrimaryFbSlotGetDisplayModeCount, // 313
    kPrimaryFbSlotGetDisplayModes,     // 314
    kPrimaryFbSlotGetInfoForMode,      // 315
    kPrimaryFbSlotGetPixelFmtsForMode, // 316
    kPrimaryFbSlotGetPixelInfo,        // 317
    kPrimaryFbSlotGetCurrentMode,      // 318
};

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
    }
    return "unknown";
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
    if (bytes[0] != 0x55u || bytes[1] != 0x48u || bytes[2] != 0x89u || bytes[3] != 0xE5u) {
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

} // namespace garnet_latebind
