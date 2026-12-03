// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Darwin 24.x (macOS 15) and Darwin 25.x (macOS 26) private display/accelerator
// offset profile table and fail-closed resolver requiring live LC_UUID parity
// plus LC_SYMTAB dual-anchor KASLR and vtable slot proof before activation.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace garnet::latebind {

constexpr uint16_t kDarwinMacOs15Major = 24u;
constexpr uint16_t kDarwinMacOs26Major = 25u;

// x86_64 SysKC kext region starts at 0xFFFFFF7F00000000; BootKC starts at 0xFFFFFF8000000000.
constexpr uint64_t kKernelCanonicalMin = 0xFFFFFF7F00000000ULL;
constexpr uint64_t kPageMask           = 0xFFFULL;
constexpr size_t   kUuidSize           = 16u;
constexpr uint32_t kVtableHeaderPtrs   = 2u; // Itanium ABI offset-to-top + RTTI
constexpr uint32_t kMaxVtableSlots     = 512u;
constexpr uint32_t kMaxSymtabEntries   = 2000000u;
constexpr uint32_t kMaxStrtabBytes     = 32u * 1024u * 1024u;
constexpr uint8_t  kVtableSlotStride   = 8u;

constexpr uint32_t kMachMagic64        = 0xFEEDFACFu;
constexpr uint32_t kCpuTypeX86_64      = 0x01000007u;
constexpr uint32_t kFileTypeKextBundle = 11u;
constexpr uint32_t kFileTypeFileset    = 12u;
constexpr uint32_t kLcSymtab           = 0x00000002u;
constexpr uint32_t kLcSegment64        = 0x00000019u;
constexpr uint32_t kLcUuid             = 0x0000001Bu;
constexpr uint32_t kLcFilesetEntry     = 0x80000035u;

constexpr char kIOGraphicsBundleID[] = "com.apple.iokit.IOGraphicsFamily";
constexpr char kIOAccel2BundleID[]   = "com.apple.iokit.IOAcceleratorFamily2";

constexpr char kSymIOFramebufferMeta[]             = "__ZN13IOFramebuffer10gMetaClassE";
constexpr char kSymIOFramebufferVtable[]           = "__ZTV13IOFramebuffer";
constexpr char kSymIOFramebufferEnableController[] = "__ZN13IOFramebuffer16enableControllerEv";
constexpr char kSymIOFramebufferSetDisplayMode[]   = "__ZN13IOFramebuffer14setDisplayModeEii";
constexpr char kSymIOGraphicsAccel2Meta[]          = "__ZN22IOGraphicsAccelerator210gMetaClassE";
constexpr char kSymIOGraphicsAccel2Vtable[]        = "__ZTV22IOGraphicsAccelerator2";
constexpr char kSymIOAccelDisplayMachineVtable[]   = "__ZTV21IOAccelDisplayMachine";
constexpr char kSymIOAccelDisplayPipeVtable[]      = "__ZTV18IOAccelDisplayPipe";
constexpr char kSymIOAccelDisplayPipePerformTxn[]  = "__ZN18IOAccelDisplayPipe18performTransactionEPv";

// Runtime late-bind resolution never mutates NVRAM; failure falls back to VESA+SSH.
constexpr bool kNvramWriteAllowedDefault = false;

enum class FallbackMode : uint8_t {
    kNone       = 0u,
    kVesaAndSsh = 1u,
};

inline const char *fallback_mode_name(FallbackMode m) {
    switch (m) {
    case FallbackMode::kNone:       return "none";
    case FallbackMode::kVesaAndSsh: return "vesa-ssh-fallback";
    }
    return "unknown";
}

struct DarwinKernelVersion {
    uint16_t major { 0u };
    uint16_t minor { 0u };
    uint16_t patch { 0u };

    constexpr bool operator==(const DarwinKernelVersion &o) const {
        return major == o.major && minor == o.minor && patch == o.patch;
    }

    constexpr bool operator!=(const DarwinKernelVersion &o) const {
        return !(*this == o);
    }
};

constexpr bool is_supported_darwin_version(DarwinKernelVersion v) {
    return v.major == kDarwinMacOs15Major || v.major == kDarwinMacOs26Major;
}

inline bool parse_darwin_version(const char *s, DarwinKernelVersion &out) {
    out = DarwinKernelVersion {};
    if (!s || !*s) return false;
    uint16_t parts[3] = { 0u, 0u, 0u };
    for (int idx = 0; idx < 3; ++idx) {
        if (*s < '0' || *s > '9') return false;
        uint32_t acc = 0u;
        uint32_t digits = 0u;
        while (*s >= '0' && *s <= '9') {
            acc = acc * 10u + static_cast<uint32_t>(*s - '0');
            ++s;
            ++digits;
            if (digits > 4u || acc > 9999u) return false;
        }
        parts[idx] = static_cast<uint16_t>(acc);
        if (idx < 2) {
            if (*s != '.') return false;
            ++s;
        }
    }
    if (*s != '\0') return false;
    out.major = parts[0];
    out.minor = parts[1];
    out.patch = parts[2];
    return true;
}

enum class DispProfileStatus : uint32_t {
    kOk = 0u,
    kUnsupportedDarwinVersion,
    kProfileNotFound,
    kMalformedUuid,
    kLiveUuidMismatch,
    kInvalidMachO,
    kMissingAnchorSymbol,
    kNonCanonicalAddress,
    kDualAnchorSlideMismatch,
    kSlideUnaligned,
    kClassSizeOutOfBounds,
    kVtableInvalid,
    kVtableAddressMismatch,
    kSymbolSlotMismatch,
    kSlotOffsetOutOfRange,
};

inline const char *disp_profile_status_name(DispProfileStatus st) {
    switch (st) {
    case DispProfileStatus::kOk:                       return "ok";
    case DispProfileStatus::kUnsupportedDarwinVersion: return "unsupported-darwin-version";
    case DispProfileStatus::kProfileNotFound:          return "profile-not-found";
    case DispProfileStatus::kMalformedUuid:            return "malformed-uuid";
    case DispProfileStatus::kLiveUuidMismatch:         return "live-uuid-mismatch";
    case DispProfileStatus::kInvalidMachO:             return "invalid-macho";
    case DispProfileStatus::kMissingAnchorSymbol:      return "missing-anchor-symbol";
    case DispProfileStatus::kNonCanonicalAddress:      return "non-canonical-address";
    case DispProfileStatus::kDualAnchorSlideMismatch:  return "dual-anchor-slide-mismatch";
    case DispProfileStatus::kSlideUnaligned:           return "slide-unaligned";
    case DispProfileStatus::kClassSizeOutOfBounds:     return "class-size-out-of-bounds";
    case DispProfileStatus::kVtableInvalid:            return "vtable-invalid";
    case DispProfileStatus::kVtableAddressMismatch:    return "vtable-address-mismatch";
    case DispProfileStatus::kSymbolSlotMismatch:       return "symbol-slot-mismatch";
    case DispProfileStatus::kSlotOffsetOutOfRange:     return "slot-offset-out-of-range";
    }
    return "unknown";
}

struct ClassProfileBounds {
    uint32_t sizeMin;
    uint32_t sizeMax;
    uint32_t slotsMin;
    uint32_t slotsMax;
    uint32_t expectedPureSlots;

    constexpr bool sizeInRange(uint32_t sz) const {
        return sz >= sizeMin && sz <= sizeMax && (sz & 7u) == 0u;
    }

    constexpr bool slotsInRange(uint32_t ns) const {
        return ns >= slotsMin && ns <= slotsMax && ns <= kMaxVtableSlots;
    }
};

struct DispOffsetProfile {
    uint16_t           darwinMajor;
    uint16_t           darwinMinorMin;
    uint16_t           darwinMinorMax;
    const char        *profileId;
    const char        *osLabel;
    ClassProfileBounds ioFramebuffer;
    ClassProfileBounds ioGraphicsAccel2;
    ClassProfileBounds ioAccelDisplayMachine;
    ClassProfileBounds ioAccelDisplayPipe;
    // IOFramebuffer keeps 7 contiguous pure virtuals between enableController and setDisplayMode.
    uint16_t           fbEnableToSetModeDelta;
    // Allowed slot window for IOAccelDisplayPipe::performTransaction; exact slot is proved via LC_SYMTAB.
    uint16_t           pipePerformTxnSlotMin;
    uint16_t           pipePerformTxnSlotMax;
    uint8_t            vtableSlotStrideBytes;
    bool               requireLiveUuidAndSymtab;
};

constexpr DispOffsetProfile kDispOffsetProfiles[] = {
    {
        kDarwinMacOs15Major,
        0u,
        99u,
        "darwin24-macos15",
        "macOS 15 (Darwin 24.x)",
        { 0x0180u, 0x0800u, 300u, kMaxVtableSlots,  8u }, // IOFramebuffer
        { 0x0800u, 0x2000u, 300u, kMaxVtableSlots, 17u }, // IOGraphicsAccelerator2
        { 0x0100u, 0x0400u, 240u, kMaxVtableSlots,  2u }, // IOAccelDisplayMachine
        { 0x0200u, 0x0800u, 250u, kMaxVtableSlots,  0u }, // IOAccelDisplayPipe
        8u,
        240u,
        340u,
        kVtableSlotStride,
        true,
    },
    {
        kDarwinMacOs26Major,
        0u,
        99u,
        "darwin25-macos26",
        "macOS 26 (Darwin 25.x)",
        { 0x0180u, 0x0800u, 300u, kMaxVtableSlots,  8u }, // IOFramebuffer
        { 0x0800u, 0x2000u, 320u, kMaxVtableSlots, 17u }, // IOGraphicsAccelerator2
        { 0x0100u, 0x0400u, 260u, kMaxVtableSlots,  2u }, // IOAccelDisplayMachine
        { 0x0200u, 0x0800u, 280u, kMaxVtableSlots,  0u }, // IOAccelDisplayPipe
        8u,
        260u,
        340u,
        kVtableSlotStride,
        true,
    },
};

constexpr size_t kDispOffsetProfileCount =
    sizeof(kDispOffsetProfiles) / sizeof(kDispOffsetProfiles[0]);

namespace detail {

constexpr bool class_bounds_valid(const ClassProfileBounds &b) {
    return b.sizeMin >= 0x40u && (b.sizeMin & 7u) == 0u &&
           b.sizeMax >= b.sizeMin && (b.sizeMax & 7u) == 0u &&
           b.slotsMin > 0u && b.slotsMax >= b.slotsMin && b.slotsMax <= kMaxVtableSlots;
}

constexpr bool profile_table_valid() {
    for (size_t i = 0u; i < kDispOffsetProfileCount; ++i) {
        const DispOffsetProfile &p = kDispOffsetProfiles[i];
        if (p.darwinMajor != kDarwinMacOs15Major && p.darwinMajor != kDarwinMacOs26Major) return false;
        if (p.darwinMinorMin > p.darwinMinorMax) return false;
        if (!class_bounds_valid(p.ioFramebuffer) ||
            !class_bounds_valid(p.ioGraphicsAccel2) ||
            !class_bounds_valid(p.ioAccelDisplayMachine) ||
            !class_bounds_valid(p.ioAccelDisplayPipe)) {
            return false;
        }
        if (p.fbEnableToSetModeDelta == 0u) return false;
        if (p.pipePerformTxnSlotMin > p.pipePerformTxnSlotMax) return false;
        if (p.vtableSlotStrideBytes != kVtableSlotStride) return false;
        if (!p.requireLiveUuidAndSymtab) return false;
    }
    return true;
}

inline uint32_t read_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0])
         | (static_cast<uint32_t>(p[1]) << 8u)
         | (static_cast<uint32_t>(p[2]) << 16u)
         | (static_cast<uint32_t>(p[3]) << 24u);
}

inline uint64_t read_le64(const uint8_t *p) {
    return static_cast<uint64_t>(read_le32(p))
         | (static_cast<uint64_t>(read_le32(p + 4u)) << 32u);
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

} // namespace detail

static_assert(detail::profile_table_valid(), "DispOffsetProfile table invariants");

inline const DispOffsetProfile *find_disp_offset_profile(DarwinKernelVersion ver) {
    if (!is_supported_darwin_version(ver)) return nullptr;
    for (size_t i = 0u; i < kDispOffsetProfileCount; ++i) {
        const DispOffsetProfile &p = kDispOffsetProfiles[i];
        if (p.darwinMajor == ver.major &&
            ver.minor >= p.darwinMinorMin &&
            ver.minor <= p.darwinMinorMax) {
            return &p;
        }
    }
    return nullptr;
}

inline bool is_canonical_kernel_addr(uint64_t addr) {
    return addr >= kKernelCanonicalMin;
}

inline bool is_valid_image_uuid(const uint8_t uuid[kUuidSize]) {
    if (!uuid) return false;
    uint8_t orAll = 0u;
    uint8_t andAll = 0xFFu;
    for (size_t i = 0u; i < kUuidSize; ++i) {
        orAll |= uuid[i];
        andAll &= uuid[i];
    }
    return orAll != 0u && andAll != 0xFFu;
}

inline bool uuid_equal_ct(const uint8_t a[kUuidSize], const uint8_t b[kUuidSize]) {
    if (!a || !b) return false;
    uint8_t diff = 0u;
    for (size_t i = 0u; i < kUuidSize; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0u;
}

struct MachoSymtabRange {
    uint32_t symoff  { 0u };
    uint32_t nsyms   { 0u };
    uint32_t stroff  { 0u };
    uint32_t strsize { 0u };
};

// Extract non-zero LC_UUID from a 64-bit x86_64 Mach-O kext/fileset header.
inline DispProfileStatus parse_macho_subimage_uuid(const uint8_t *hdrBuf, size_t hdrLen,
                                                   uint8_t outUuid[kUuidSize]) {
    if (!hdrBuf || !outUuid || hdrLen < 32u) return DispProfileStatus::kInvalidMachO;
    memset(outUuid, 0, kUuidSize);

    const uint32_t magic      = detail::read_le32(hdrBuf + 0u);
    const uint32_t cputype    = detail::read_le32(hdrBuf + 4u);
    const uint32_t filetype   = detail::read_le32(hdrBuf + 12u);
    const uint32_t ncmds      = detail::read_le32(hdrBuf + 16u);
    const uint32_t sizeofcmds = detail::read_le32(hdrBuf + 20u);
    if (magic != kMachMagic64 || cputype != kCpuTypeX86_64 ||
        (filetype != kFileTypeKextBundle && filetype != kFileTypeFileset) ||
        ncmds == 0u || sizeofcmds < 8u || sizeofcmds > hdrLen - 32u) {
        return DispProfileStatus::kInvalidMachO;
    }

    size_t off = 32u;
    const size_t end = 32u + static_cast<size_t>(sizeofcmds);
    uint32_t uuidCount = 0u;
    for (uint32_t i = 0u; i < ncmds; ++i) {
        if (off + 8u > end) {
            memset(outUuid, 0, kUuidSize);
            return DispProfileStatus::kInvalidMachO;
        }
        const uint32_t cmd     = detail::read_le32(hdrBuf + off);
        const uint32_t cmdsize = detail::read_le32(hdrBuf + off + 4u);
        if (cmdsize < 8u || cmdsize > end - off) {
            memset(outUuid, 0, kUuidSize);
            return DispProfileStatus::kInvalidMachO;
        }
        if (cmd == kLcUuid) {
            if (cmdsize < 24u || uuidCount > 0u) {
                memset(outUuid, 0, kUuidSize);
                return DispProfileStatus::kInvalidMachO;
            }
            memcpy(outUuid, hdrBuf + off + 8u, kUuidSize);
            ++uuidCount;
        }
        off += static_cast<size_t>(cmdsize);
    }
    if (uuidCount != 1u || !is_valid_image_uuid(outUuid)) {
        memset(outUuid, 0, kUuidSize);
        return DispProfileStatus::kMalformedUuid;
    }
    return DispProfileStatus::kOk;
}

// Extract and bounds-check LC_SYMTAB from an on-disk Mach-O subimage header.
inline DispProfileStatus parse_macho_subimage_symtab(const uint8_t *hdrBuf, size_t hdrLen,
                                                     uint64_t imageFileSize,
                                                     MachoSymtabRange &out) {
    out = MachoSymtabRange {};
    if (!hdrBuf || hdrLen < 32u) return DispProfileStatus::kInvalidMachO;

    const uint32_t magic      = detail::read_le32(hdrBuf + 0u);
    const uint32_t cputype    = detail::read_le32(hdrBuf + 4u);
    const uint32_t filetype   = detail::read_le32(hdrBuf + 12u);
    const uint32_t ncmds      = detail::read_le32(hdrBuf + 16u);
    const uint32_t sizeofcmds = detail::read_le32(hdrBuf + 20u);
    if (magic != kMachMagic64 || cputype != kCpuTypeX86_64 ||
        (filetype != kFileTypeKextBundle && filetype != kFileTypeFileset) ||
        ncmds == 0u || sizeofcmds < 8u || sizeofcmds > hdrLen - 32u) {
        return DispProfileStatus::kInvalidMachO;
    }

    size_t off = 32u;
    const size_t end = 32u + static_cast<size_t>(sizeofcmds);
    uint32_t symtabCount = 0u;
    for (uint32_t i = 0u; i < ncmds; ++i) {
        if (off + 8u > end) {
            out = MachoSymtabRange {};
            return DispProfileStatus::kInvalidMachO;
        }
        const uint32_t cmd     = detail::read_le32(hdrBuf + off);
        const uint32_t cmdsize = detail::read_le32(hdrBuf + off + 4u);
        if (cmdsize < 8u || cmdsize > end - off) {
            out = MachoSymtabRange {};
            return DispProfileStatus::kInvalidMachO;
        }
        if (cmd == kLcSymtab) {
            if (cmdsize < 24u || symtabCount > 0u) {
                out = MachoSymtabRange {};
                return DispProfileStatus::kInvalidMachO;
            }
            const uint32_t symoff  = detail::read_le32(hdrBuf + off + 8u);
            const uint32_t nsyms   = detail::read_le32(hdrBuf + off + 12u);
            const uint32_t stroff  = detail::read_le32(hdrBuf + off + 16u);
            const uint32_t strsize = detail::read_le32(hdrBuf + off + 20u);
            if (nsyms == 0u || nsyms > kMaxSymtabEntries ||
                strsize == 0u || strsize > kMaxStrtabBytes) {
                out = MachoSymtabRange {};
                return DispProfileStatus::kInvalidMachO;
            }
            const uint64_t symEnd = static_cast<uint64_t>(symoff) + static_cast<uint64_t>(nsyms) * 16ULL;
            const uint64_t strEnd = static_cast<uint64_t>(stroff) + static_cast<uint64_t>(strsize);
            if (imageFileSize > 0ULL && (symEnd > imageFileSize || strEnd > imageFileSize)) {
                out = MachoSymtabRange {};
                return DispProfileStatus::kInvalidMachO;
            }
            out.symoff = symoff;
            out.nsyms = nsyms;
            out.stroff = stroff;
            out.strsize = strsize;
            ++symtabCount;
        }
        off += static_cast<size_t>(cmdsize);
    }
    return (symtabCount == 1u) ? DispProfileStatus::kOk : DispProfileStatus::kInvalidMachO;
}

struct SymtabSlice {
    const uint8_t *nlistBuf { nullptr };
    uint32_t       nsyms    { 0u };
    const uint8_t *strBuf   { nullptr };
    uint32_t       strsize  { 0u };
};

// Resolve a single unique defined kernel symbol from an LC_SYMTAB nlist_64 table.
inline bool resolve_symtab_symbol(const SymtabSlice &symtab, const char *symName,
                                  uint64_t &outDiskAddr) {
    outDiskAddr = 0ULL;
    if (!symtab.nlistBuf || !symtab.strBuf || !symName || symName[0] == '\0' ||
        symtab.nsyms == 0u || symtab.nsyms > kMaxSymtabEntries ||
        symtab.strsize == 0u || symtab.strsize > kMaxStrtabBytes) {
        return false;
    }

    uint32_t matches = 0u;
    uint64_t foundAddr = 0ULL;
    for (uint32_t i = 0u; i < symtab.nsyms; ++i) {
        const uint8_t *ent = symtab.nlistBuf + static_cast<size_t>(i) * 16u;
        const uint32_t strx  = detail::read_le32(ent + 0u);
        const uint8_t  ntype = ent[4u];
        const uint64_t nval  = detail::read_le64(ent + 8u);

        if ((ntype & 0xE0u) != 0u || (ntype & 0x0Eu) == 0u) continue;
        if (strx >= symtab.strsize || !is_canonical_kernel_addr(nval)) continue;
        if (detail::cstr_equals_bounded(symtab.strBuf + strx,
                                        static_cast<size_t>(symtab.strsize - strx),
                                        symName)) {
            foundAddr = nval;
            ++matches;
            if (matches > 1u) return false;
        }
    }
    if (matches != 1u) return false;
    outDiskAddr = foundAddr;
    return true;
}

inline DispProfileStatus verify_dual_anchor_kaslr_slide(uint64_t liveGfxMeta, uint64_t diskGfxMeta,
                                                        uint64_t liveAccMeta, uint64_t diskAccMeta,
                                                        uint64_t &outSlide) {
    outSlide = 0ULL;
    if (!is_canonical_kernel_addr(liveGfxMeta) || !is_canonical_kernel_addr(diskGfxMeta) ||
        !is_canonical_kernel_addr(liveAccMeta) || !is_canonical_kernel_addr(diskAccMeta)) {
        return DispProfileStatus::kNonCanonicalAddress;
    }
    const uint64_t slideGfx = liveGfxMeta - diskGfxMeta;
    const uint64_t slideAcc = liveAccMeta - diskAccMeta;
    if (slideGfx != slideAcc) {
        return DispProfileStatus::kDualAnchorSlideMismatch;
    }
    if ((slideGfx & kPageMask) != 0ULL) {
        return DispProfileStatus::kSlideUnaligned;
    }
    outSlide = slideGfx;
    return DispProfileStatus::kOk;
}

inline DispProfileStatus measure_vtable_slots(const uintptr_t *liveVtWithHdr,
                                              uint32_t minSlots, uint32_t maxSlots,
                                              uint32_t &outNSlots) {
    outNSlots = 0u;
    if (!liveVtWithHdr || maxSlots == 0u || maxSlots > kMaxVtableSlots || minSlots > maxSlots) {
        return DispProfileStatus::kVtableInvalid;
    }
    if (liveVtWithHdr[0] != 0u || liveVtWithHdr[1] != 0u) {
        return DispProfileStatus::kVtableInvalid;
    }
    const uintptr_t *slots = liveVtWithHdr + kVtableHeaderPtrs;
    for (uint32_t i = 0u; i <= maxSlots; ++i) {
        if (slots[i] == 0u) {
            if (i < minSlots) return DispProfileStatus::kVtableInvalid;
            outNSlots = i;
            return DispProfileStatus::kOk;
        }
        if (!is_canonical_kernel_addr(static_cast<uint64_t>(slots[i]))) {
            return DispProfileStatus::kNonCanonicalAddress;
        }
    }
    return DispProfileStatus::kVtableInvalid;
}

inline bool find_unique_vtable_slot(const uintptr_t *liveVtWithHdr, uint32_t nslots,
                                    uint64_t liveTargetAddr, uint16_t &outSlot) {
    outSlot = 0u;
    if (!liveVtWithHdr || nslots == 0u || nslots > kMaxVtableSlots ||
        !is_canonical_kernel_addr(liveTargetAddr)) {
        return false;
    }
    const uintptr_t *slots = liveVtWithHdr + kVtableHeaderPtrs;
    uint32_t matches = 0u;
    for (uint32_t s = 0u; s < nslots; ++s) {
        if (static_cast<uint64_t>(slots[s]) == liveTargetAddr) {
            outSlot = static_cast<uint16_t>(s);
            ++matches;
            if (matches > 1u) return false;
        }
    }
    return matches == 1u;
}

struct ImageUuidProof {
    uint8_t diskUuid[kUuidSize] {};
    uint8_t liveUuid[kUuidSize] {};
    bool    diskPresent { false };
    bool    livePresent { false };
};

inline DispProfileStatus build_uuid_proof_from_headers(const uint8_t *diskHdr, size_t diskLen,
                                                       const uint8_t *liveHdr, size_t liveLen,
                                                       ImageUuidProof &out) {
    out = ImageUuidProof {};
    DispProfileStatus st = parse_macho_subimage_uuid(diskHdr, diskLen, out.diskUuid);
    if (st != DispProfileStatus::kOk) return st;
    out.diskPresent = true;
    st = parse_macho_subimage_uuid(liveHdr, liveLen, out.liveUuid);
    if (st != DispProfileStatus::kOk) return st;
    out.livePresent = true;
    return DispProfileStatus::kOk;
}

struct ObservedClassVtable {
    uint32_t         classSize        { 0u };
    uint64_t         liveVtKernelAddr { 0ULL };
    const uintptr_t *liveVtWithHdr    { nullptr };
};

struct DispOffsetProbeInput {
    DarwinKernelVersion darwinVersion {};
    ImageUuidProof      gfxUuid       {};
    ImageUuidProof      accUuid       {};
    SymtabSlice         gfxSymtab     {};
    SymtabSlice         accSymtab     {};
    uint64_t            liveGfxMetaAddr { 0ULL };
    uint64_t            liveAccMetaAddr { 0ULL };
    ObservedClassVtable ioFramebuffer        {};
    ObservedClassVtable ioGraphicsAccel2     {};
    ObservedClassVtable ioAccelDisplayMachine {};
    ObservedClassVtable ioAccelDisplayPipe   {};
};

struct DispOffsetResolution {
    DispProfileStatus        status                  { DispProfileStatus::kProfileNotFound };
    FallbackMode             fallback                { FallbackMode::kVesaAndSsh };
    bool                     activated               { false };
    bool                     nvram_write_allowed     { kNvramWriteAllowedDefault };
    const DispOffsetProfile *profile                 { nullptr };
    uint64_t                 kaslrSlide              { 0ULL };
    uint32_t                 fbClassSize             { 0u };
    uint32_t                 fbNSlots                { 0u };
    uint16_t                 fbSlotEnableController  { 0u };
    uint16_t                 fbSlotSetDisplayMode    { 0u };
    uint32_t                 fbEnableControllerOff   { 0u };
    uint32_t                 fbSetDisplayModeOff     { 0u };
    uint32_t                 accelClassSize          { 0u };
    uint32_t                 accelNSlots             { 0u };
    uint32_t                 dispMachineClassSize    { 0u };
    uint32_t                 dispMachineNSlots       { 0u };
    uint32_t                 pipeClassSize           { 0u };
    uint32_t                 pipeNSlots              { 0u };
    uint16_t                 pipeSlotPerformTxn      { 0u };
    uint32_t                 pipePerformTxnOff       { 0u };
};

namespace detail {

inline DispOffsetResolution make_profile_fallback(DispProfileStatus st,
                                                  const DispOffsetProfile *prof = nullptr) {
    DispOffsetResolution res {};
    res.status = st;
    res.fallback = FallbackMode::kVesaAndSsh;
    res.activated = false;
    res.nvram_write_allowed = false;
    res.profile = prof;
    return res;
}

inline DispProfileStatus verify_uuid_proof(const ImageUuidProof &proof) {
    if (!proof.diskPresent || !proof.livePresent ||
        !is_valid_image_uuid(proof.diskUuid) || !is_valid_image_uuid(proof.liveUuid)) {
        return DispProfileStatus::kMalformedUuid;
    }
    if (!uuid_equal_ct(proof.diskUuid, proof.liveUuid)) {
        return DispProfileStatus::kLiveUuidMismatch;
    }
    return DispProfileStatus::kOk;
}

inline DispProfileStatus verify_observed_class(const ObservedClassVtable &obs,
                                               const ClassProfileBounds &bounds,
                                               uint64_t expectedLiveVtAddr,
                                               uint32_t &outNSlots) {
    outNSlots = 0u;
    if (!bounds.sizeInRange(obs.classSize)) {
        return DispProfileStatus::kClassSizeOutOfBounds;
    }
    if (!is_canonical_kernel_addr(obs.liveVtKernelAddr) || !is_canonical_kernel_addr(expectedLiveVtAddr)) {
        return DispProfileStatus::kNonCanonicalAddress;
    }
    if (obs.liveVtKernelAddr != expectedLiveVtAddr) {
        return DispProfileStatus::kVtableAddressMismatch;
    }
    return measure_vtable_slots(obs.liveVtWithHdr, bounds.slotsMin, bounds.slotsMax, outNSlots);
}

} // namespace detail

// Fail-closed Darwin 24/25 display/accelerator profile resolver.
// Any missing or mismatched LC_UUID, LC_SYMTAB symbol, KASLR slide, class bound,
// or vtable slot returns VESA+SSH fallback with nvram_write_allowed == false.
inline DispOffsetResolution resolve_disp_offset_profile(const DispOffsetProbeInput &in) {
    if (!is_supported_darwin_version(in.darwinVersion)) {
        return detail::make_profile_fallback(DispProfileStatus::kUnsupportedDarwinVersion);
    }

    const DispOffsetProfile *prof = find_disp_offset_profile(in.darwinVersion);
    if (!prof || !prof->requireLiveUuidAndSymtab) {
        return detail::make_profile_fallback(DispProfileStatus::kProfileNotFound);
    }

    // 1. Live LC_UUID parity for both IOGraphicsFamily and IOAcceleratorFamily2.
    DispProfileStatus st = detail::verify_uuid_proof(in.gfxUuid);
    if (st != DispProfileStatus::kOk) return detail::make_profile_fallback(st, prof);
    st = detail::verify_uuid_proof(in.accUuid);
    if (st != DispProfileStatus::kOk) return detail::make_profile_fallback(st, prof);

    // 2. LC_SYMTAB resolution for anchor metaclasses, vtables, and key virtual methods.
    uint64_t diskGfxMeta = 0ULL, diskFbVt = 0ULL, diskFbEnable = 0ULL, diskFbSetMode = 0ULL;
    uint64_t diskAccMeta = 0ULL, diskAccVt = 0ULL, diskDispMachVt = 0ULL;
    uint64_t diskPipeVt = 0ULL, diskPipePerformTxn = 0ULL;

    if (!resolve_symtab_symbol(in.gfxSymtab, kSymIOFramebufferMeta, diskGfxMeta) ||
        !resolve_symtab_symbol(in.gfxSymtab, kSymIOFramebufferVtable, diskFbVt) ||
        !resolve_symtab_symbol(in.gfxSymtab, kSymIOFramebufferEnableController, diskFbEnable) ||
        !resolve_symtab_symbol(in.gfxSymtab, kSymIOFramebufferSetDisplayMode, diskFbSetMode) ||
        !resolve_symtab_symbol(in.accSymtab, kSymIOGraphicsAccel2Meta, diskAccMeta) ||
        !resolve_symtab_symbol(in.accSymtab, kSymIOGraphicsAccel2Vtable, diskAccVt) ||
        !resolve_symtab_symbol(in.accSymtab, kSymIOAccelDisplayMachineVtable, diskDispMachVt) ||
        !resolve_symtab_symbol(in.accSymtab, kSymIOAccelDisplayPipeVtable, diskPipeVt) ||
        !resolve_symtab_symbol(in.accSymtab, kSymIOAccelDisplayPipePerformTxn, diskPipePerformTxn)) {
        return detail::make_profile_fallback(DispProfileStatus::kMissingAnchorSymbol, prof);
    }

    // 3. Dual-anchor KASLR slide proof across IOGraphicsFamily and IOAcceleratorFamily2.
    uint64_t slide = 0ULL;
    st = verify_dual_anchor_kaslr_slide(in.liveGfxMetaAddr, diskGfxMeta,
                                        in.liveAccMetaAddr, diskAccMeta,
                                        slide);
    if (st != DispProfileStatus::kOk) return detail::make_profile_fallback(st, prof);

    // 4. Verify live class sizes, vtable addresses (matching slid LC_SYMTAB __ZTV*), and lengths.
    uint32_t fbSlots = 0u, accSlots = 0u, dispMachSlots = 0u, pipeSlots = 0u;
    st = detail::verify_observed_class(in.ioFramebuffer, prof->ioFramebuffer, diskFbVt + slide, fbSlots);
    if (st != DispProfileStatus::kOk) return detail::make_profile_fallback(st, prof);
    st = detail::verify_observed_class(in.ioGraphicsAccel2, prof->ioGraphicsAccel2, diskAccVt + slide, accSlots);
    if (st != DispProfileStatus::kOk) return detail::make_profile_fallback(st, prof);
    st = detail::verify_observed_class(in.ioAccelDisplayMachine, prof->ioAccelDisplayMachine, diskDispMachVt + slide, dispMachSlots);
    if (st != DispProfileStatus::kOk) return detail::make_profile_fallback(st, prof);
    st = detail::verify_observed_class(in.ioAccelDisplayPipe, prof->ioAccelDisplayPipe, diskPipeVt + slide, pipeSlots);
    if (st != DispProfileStatus::kOk) return detail::make_profile_fallback(st, prof);

    // 5. Prove live virtual slot indices from slid LC_SYMTAB method addresses.
    uint16_t slotEnable = 0u, slotSetMode = 0u, slotPerformTxn = 0u;
    if (!find_unique_vtable_slot(in.ioFramebuffer.liveVtWithHdr, fbSlots, diskFbEnable + slide, slotEnable) ||
        !find_unique_vtable_slot(in.ioFramebuffer.liveVtWithHdr, fbSlots, diskFbSetMode + slide, slotSetMode) ||
        !find_unique_vtable_slot(in.ioAccelDisplayPipe.liveVtWithHdr, pipeSlots, diskPipePerformTxn + slide, slotPerformTxn)) {
        return detail::make_profile_fallback(DispProfileStatus::kSymbolSlotMismatch, prof);
    }

    if (static_cast<uint32_t>(slotSetMode) !=
        static_cast<uint32_t>(slotEnable) + static_cast<uint32_t>(prof->fbEnableToSetModeDelta)) {
        return detail::make_profile_fallback(DispProfileStatus::kSymbolSlotMismatch, prof);
    }
    if (slotPerformTxn < prof->pipePerformTxnSlotMin || slotPerformTxn > prof->pipePerformTxnSlotMax) {
        return detail::make_profile_fallback(DispProfileStatus::kSlotOffsetOutOfRange, prof);
    }

    DispOffsetResolution ok {};
    ok.status = DispProfileStatus::kOk;
    ok.fallback = FallbackMode::kNone;
    ok.activated = true;
    ok.nvram_write_allowed = false;
    ok.profile = prof;
    ok.kaslrSlide = slide;
    ok.fbClassSize = in.ioFramebuffer.classSize;
    ok.fbNSlots = fbSlots;
    ok.fbSlotEnableController = slotEnable;
    ok.fbSlotSetDisplayMode = slotSetMode;
    ok.fbEnableControllerOff = static_cast<uint32_t>(slotEnable) * prof->vtableSlotStrideBytes;
    ok.fbSetDisplayModeOff = static_cast<uint32_t>(slotSetMode) * prof->vtableSlotStrideBytes;
    ok.accelClassSize = in.ioGraphicsAccel2.classSize;
    ok.accelNSlots = accSlots;
    ok.dispMachineClassSize = in.ioAccelDisplayMachine.classSize;
    ok.dispMachineNSlots = dispMachSlots;
    ok.pipeClassSize = in.ioAccelDisplayPipe.classSize;
    ok.pipeNSlots = pipeSlots;
    ok.pipeSlotPerformTxn = slotPerformTxn;
    ok.pipePerformTxnOff = static_cast<uint32_t>(slotPerformTxn) * prof->vtableSlotStrideBytes;
    return ok;
}

} // namespace garnet::latebind
