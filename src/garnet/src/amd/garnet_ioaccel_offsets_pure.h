// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Runtime offset discovery for private IOAcceleratorFamily2 / IOSurface fields:
// Tier 1 virtual getters + OSMetaClass::getClassSize(), Tier 2 unique 8-byte
// OSMetaClass pointer signature scan + 2-surface distinct-geometry verification,
// Tier 3 fail-closed latch on 0 or >1 matches.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace garnet_ioaccel {

enum class ProbeState : uint8_t {
    kUnprobed = 0u,
    kProbing  = 1u,
    kValid    = 2u,
    kFailed   = 3u,
};

enum class ProbeField : uint8_t {
    kNone       = 0u,
    kClassSize  = 1u,
    kResSysMem  = 2u,
    kResVidMem  = 3u,
    kSmMd       = 4u,
    kResDc      = 5u,
    kDcSurf     = 6u,
    kVmRes      = 7u,
    kSurfGeom   = 8u,
    kSurfId     = 9u,
    kGetLength  = 10u,
    kResStorage = 11u,
};

constexpr const char *probe_field_name(ProbeField f) {
    switch (f) {
    case ProbeField::kNone:      return "none";
    case ProbeField::kClassSize: return "class_size";
    case ProbeField::kResSysMem: return "off_res_sysmem";
    case ProbeField::kResVidMem: return "off_res_vidmem";
    case ProbeField::kSmMd:      return "off_sm_md";
    case ProbeField::kResDc:     return "off_res_dc";
    case ProbeField::kDcSurf:    return "off_dc_surf";
    case ProbeField::kVmRes:     return "off_vm_res";
    case ProbeField::kSurfGeom:  return "off_surf_geom";
    case ProbeField::kSurfId:    return "off_surf_id";
    case ProbeField::kGetLength:  return "get_length";
    case ProbeField::kResStorage: return "off_res_storage";
    default:                      return "unknown";
    }
}

constexpr const char *probe_state_name(ProbeState s) {
    switch (s) {
    case ProbeState::kUnprobed: return "unprobed";
    case ProbeState::kProbing:  return "probing";
    case ProbeState::kValid:    return "valid";
    case ProbeState::kFailed:   return "failed";
    default:                    return "unknown";
    }
}

constexpr uint32_t kMinClassSize     = 0x20u;
constexpr uint32_t kMaxClassSize     = 0x4000u;
constexpr uint32_t kScanStartOff     = 0x10u; // Skip vptr (+0x00) and OSObject retainCount (+0x08).
constexpr uint32_t kDcScanEndOff     = 0x40u; // IOSurfaceDeviceCache inner scan window [0x00..0x40].
constexpr uint32_t kMaxSurfCands     = 32u;

// Pure x86-64 decoder for IOKit getMetaClass() stubs (vtable slot 7).
// Tolerates an optional 4-byte CET endbr64 prefix (F3 0F 1E FA), 1-hop E9 rel32
// tail-call thunks, and truncated buffers near page boundaries (>= 8 bytes for
// frameless stubs). Avoids executing indirect calls on arbitrary candidate
// pointers during probing:
//   Pattern A (frame):   [endbr64] 55 48 89 e5 48 (8d|8b) 05 <disp32> 5d c3  (13 [+4] bytes)
//   Pattern B (noframe): [endbr64] 48 (8d|8b) 05 <disp32> c3                 ( 8 [+4] bytes)
//   Tail-call thunk:     [endbr64] e9 <disp32>                               ( 5 [+4] bytes)
// Opcode 0x8d (leaq disp(%rip), %rax) yields the OSMetaClass* address directly
// (Apple XNU/SysKC/AuxKC); opcode 0x8b (movq disp(%rip), %rax) yields the address
// of a global pointer holding OSMetaClass* (BootKC late_cls_get_metaclass<C>).
// When an E9 tail-call thunk is seen, returns false and sets *outTailJmpTarget
// (if non-null) to the resolved jump destination so the caller can follow 1 hop.
inline bool decode_x86_get_metaclass_stub(uint64_t fnAddr, const uint8_t *code, size_t codeLen,
                                          uint64_t *outTargetAddr,
                                          bool *outIsIndirectLoad,
                                          uint64_t *outTailJmpTarget = nullptr) {
    if (outTargetAddr) *outTargetAddr = 0ull;
    if (outIsIndirectLoad) *outIsIndirectLoad = false;
    if (outTailJmpTarget) *outTailJmpTarget = 0ull;
    if (!code || !outTargetAddr || !outIsIndirectLoad || fnAddr == 0ull || codeLen < 5u) {
        return false;
    }

    size_t off = 0u;
    if (codeLen >= 4u &&
        code[0] == 0xF3u && code[1] == 0x0Fu && code[2] == 0x1Eu && code[3] == 0xFAu) {
        off = 4u;
    }
    const size_t rem = codeLen - off;
    const uint8_t *p = code + off;
    const uint64_t curAddr = fnAddr + static_cast<uint64_t>(off);

    if (rem >= 5u && p[0] == 0xE9u) {
        if (outTailJmpTarget) {
            const uint32_t dispU = static_cast<uint32_t>(p[1]) |
                                   (static_cast<uint32_t>(p[2]) << 8) |
                                   (static_cast<uint32_t>(p[3]) << 16) |
                                   (static_cast<uint32_t>(p[4]) << 24);
            const int64_t dispS = static_cast<int64_t>(static_cast<int32_t>(dispU));
            *outTailJmpTarget = static_cast<uint64_t>(static_cast<int64_t>(curAddr + 5ull) + dispS);
        }
        return false;
    }

    uint32_t opOff = 0u;
    uint32_t ripOff = 0u;
    if (rem >= 13u &&
        p[0] == 0x55u && p[1] == 0x48u && p[2] == 0x89u && p[3] == 0xE5u &&
        p[4] == 0x48u && (p[5] == 0x8Du || p[5] == 0x8Bu) && p[6] == 0x05u &&
        p[11] == 0x5Du && p[12] == 0xC3u) {
        opOff = 5u;
        ripOff = 11u;
    } else if (rem >= 8u &&
               p[0] == 0x48u && (p[1] == 0x8Du || p[1] == 0x8Bu) && p[2] == 0x05u &&
               p[7] == 0xC3u) {
        opOff = 1u;
        ripOff = 7u;
    } else {
        return false;
    }

    const uint32_t dispU = static_cast<uint32_t>(p[opOff + 2u]) |
                           (static_cast<uint32_t>(p[opOff + 3u]) << 8) |
                           (static_cast<uint32_t>(p[opOff + 4u]) << 16) |
                           (static_cast<uint32_t>(p[opOff + 5u]) << 24);
    const int64_t dispS = static_cast<int64_t>(static_cast<int32_t>(dispU));
    const uint64_t rip = curAddr + static_cast<uint64_t>(ripOff);
    *outTargetAddr = static_cast<uint64_t>(static_cast<int64_t>(rip) + dispS);
    *outIsIndirectLoad = (p[opOff] == 0x8Bu);
    return true;
}

// Freestanding Mach-O MH_FILESET helpers for SystemKernelExtensions.kc dynamic
// verification of IOAccelMemory::getLength() without hardcoding a vtable slot.
constexpr uint64_t kMaxSysKcFileBytes = 1024ull * 1024ull * 1024ull;
constexpr uint32_t kMaxSysKcNsyms     = 500000u;
constexpr uint32_t kMaxSysKcStrtab    = 32u * 1024u * 1024u;

inline uint32_t kc_read_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t kc_read_le64(const uint8_t *p) {
    return static_cast<uint64_t>(kc_read_le32(p)) |
           (static_cast<uint64_t>(kc_read_le32(p + 4u)) << 32);
}

inline bool kc_cstr_eq(const uint8_t *buf, size_t maxLen, const char *target) {
    if (!buf || !target) return false;
    size_t i = 0u;
    while (i < maxLen && target[i] != '\0') {
        if (buf[i] != static_cast<uint8_t>(target[i])) return false;
        ++i;
    }
    if (target[i] != '\0') return false;
    return (i == maxLen) || (buf[i] == 0u);
}

struct SysKcSubimageInfo {
    uint64_t fileoff  { 0ull };
    uint64_t vmaddr   { 0ull };
    uint32_t symoff   { 0u };
    uint32_t nsyms    { 0u };
    uint32_t stroff   { 0u };
    uint32_t strsize  { 0u };
    uint64_t textVm   { 0ull };
    uint64_t textSize { 0ull };
};

inline bool find_fileset_bundle(const uint8_t *hdrBuf, size_t hdrLen,
                                uint64_t fileSize, const char *bundleId,
                                uint64_t *outVmaddr, uint64_t *outFileoff) {
    if (outVmaddr) *outVmaddr = 0ull;
    if (outFileoff) *outFileoff = 0ull;
    if (!hdrBuf || !bundleId || hdrLen < 32u || fileSize < 32u || fileSize > kMaxSysKcFileBytes) {
        return false;
    }
    if (kc_read_le32(hdrBuf + 0u) != 0xFEEDFACFu ||
        kc_read_le32(hdrBuf + 4u) != 0x01000007u ||
        kc_read_le32(hdrBuf + 12u) != 0xCu) {
        return false;
    }
    const uint32_t ncmds = kc_read_le32(hdrBuf + 16u);
    const uint32_t sizeofcmds = kc_read_le32(hdrBuf + 20u);
    if (ncmds == 0u || sizeofcmds < 8u || sizeofcmds > hdrLen - 32u ||
        32ull + static_cast<uint64_t>(sizeofcmds) > fileSize) {
        return false;
    }
    size_t off = 32u;
    const size_t end = 32u + static_cast<size_t>(sizeofcmds);
    for (uint32_t i = 0u; i < ncmds; ++i) {
        if (off + 8u > end) return false;
        const uint32_t cmd = kc_read_le32(hdrBuf + off);
        const uint32_t csz = kc_read_le32(hdrBuf + off + 4u);
        if (csz < 8u || (csz & 3u) != 0u || csz > end - off) return false;
        if (cmd == 0x80000035u && csz >= 32u) { // LC_FILESET_ENTRY
            const uint64_t vmaddr  = kc_read_le64(hdrBuf + off + 8u);
            const uint64_t fileoff = kc_read_le64(hdrBuf + off + 16u);
            const uint32_t nameOff = kc_read_le32(hdrBuf + off + 24u);
            if (nameOff >= 24u && nameOff < csz &&
                kc_cstr_eq(hdrBuf + off + nameOff, static_cast<size_t>(csz - nameOff), bundleId)) {
                if (fileoff + 32ull > fileSize) return false;
                if (outVmaddr) *outVmaddr = vmaddr;
                if (outFileoff) *outFileoff = fileoff;
                return true;
            }
        }
        off += static_cast<size_t>(csz);
    }
    return false;
}

inline bool parse_fileset_subimage_symtab(const uint8_t *subHdr, size_t subHdrLen,
                                          uint64_t fileSize, SysKcSubimageInfo &out) {
    if (!subHdr || subHdrLen < 32u || fileSize < 32u || fileSize > kMaxSysKcFileBytes) {
        return false;
    }
    if (kc_read_le32(subHdr + 0u) != 0xFEEDFACFu ||
        kc_read_le32(subHdr + 4u) != 0x01000007u) {
        return false;
    }
    const uint32_t ncmds = kc_read_le32(subHdr + 16u);
    const uint32_t sizeofcmds = kc_read_le32(subHdr + 20u);
    if (ncmds == 0u || sizeofcmds < 8u || sizeofcmds > subHdrLen - 32u) return false;

    bool gotSym = false;
    bool gotText = false;
    size_t off = 32u;
    const size_t end = 32u + static_cast<size_t>(sizeofcmds);
    for (uint32_t i = 0u; i < ncmds; ++i) {
        if (off + 8u > end) return false;
        const uint32_t cmd = kc_read_le32(subHdr + off);
        const uint32_t csz = kc_read_le32(subHdr + off + 4u);
        if (csz < 8u || (csz & 3u) != 0u || csz > end - off) return false;
        if (cmd == 0x2u && csz >= 24u) { // LC_SYMTAB
            const uint32_t symoff  = kc_read_le32(subHdr + off + 8u);
            const uint32_t nsyms   = kc_read_le32(subHdr + off + 12u);
            const uint32_t stroff  = kc_read_le32(subHdr + off + 16u);
            const uint32_t strsize = kc_read_le32(subHdr + off + 20u);
            if (nsyms == 0u || nsyms > kMaxSysKcNsyms ||
                strsize == 0u || strsize > kMaxSysKcStrtab) {
                return false;
            }
            const uint64_t symBytes = static_cast<uint64_t>(nsyms) * 16ull;
            if (static_cast<uint64_t>(symoff) > fileSize ||
                symBytes > fileSize - static_cast<uint64_t>(symoff) ||
                static_cast<uint64_t>(stroff) > fileSize ||
                static_cast<uint64_t>(strsize) > fileSize - static_cast<uint64_t>(stroff)) {
                return false;
            }
            out.symoff  = symoff;
            out.nsyms   = nsyms;
            out.stroff  = stroff;
            out.strsize = strsize;
            gotSym = true;
        } else if (cmd == 0x19u && csz >= 72u) { // LC_SEGMENT_64
            const bool isTextExec = kc_cstr_eq(subHdr + off + 8u, 16u, "__TEXT_EXEC");
            const bool isText     = kc_cstr_eq(subHdr + off + 8u, 16u, "__TEXT");
            if (isTextExec || (isText && !gotText)) {
                const uint64_t vm   = kc_read_le64(subHdr + off + 24u);
                const uint64_t vmsz = kc_read_le64(subHdr + off + 32u);
                if (vmsz != 0ull) {
                    out.textVm   = vm;
                    out.textSize = vmsz;
                    gotText = true;
                }
            }
        }
        off += static_cast<size_t>(csz);
    }
    return gotSym && gotText;
}

// Scan a live Itanium C++ vtable (starting at slot 0 = symbol + 16) for a unique
// entry matching one of cands[0..candCount-1]. Stops at the NULL vtable terminator.
template <class R>
inline uint32_t find_unique_vtable_slot(const R &r, uint64_t vtSlot0, uint32_t maxSlots,
                                        const uint64_t *cands, uint32_t candCount,
                                        uint32_t *outSlot, uint64_t *outFn) {
    if (outSlot) *outSlot = 0u;
    if (outFn) *outFn = 0ull;
    if (!cands || candCount == 0u || maxSlots == 0u || !r.is_kptr(vtSlot0)) return 0u;
    uint32_t matches = 0u;
    uint32_t hitSlot = 0u;
    uint64_t hitFn = 0ull;
    for (uint32_t s = 0u; s < maxSlots; ++s) {
        uint64_t fn = 0ull;
        if (!r.rd64(vtSlot0 + static_cast<uint64_t>(s) * 8ull, &fn)) break;
        if (fn == 0ull) break;
        for (uint32_t j = 0u; j < candCount; ++j) {
            if (fn == cands[j]) {
                ++matches;
                if (matches == 1u) {
                    hitSlot = s;
                    hitFn = fn;
                }
                break;
            }
        }
    }
    if (matches == 1u) {
        if (outSlot) *outSlot = hitSlot;
        if (outFn) *outFn = hitFn;
    }
    return matches;
}

struct DiscoveredOffsets {
    uint32_t res_size           { 0u };
    uint32_t vm_size            { 0u };
    uint32_t sm_size            { 0u };
    uint32_t surf_size          { 0u };

    uint32_t off_res_sysmem     { 0u };
    uint32_t off_res_sysmem_alt { 0u };
    uint32_t off_res_vidmem     { 0u };
    uint32_t off_sm_md          { 0u };
    uint32_t off_res_dc         { 0u };
    uint32_t off_dc_surf        { 0u };
    uint32_t off_res_storage    { 0u };
    uint32_t off_vm_res         { 0u };

    uint32_t off_surf_w         { 0u };
    uint32_t off_surf_h         { 0u };
    uint32_t off_surf_bpr       { 0u };
    uint32_t off_surf_id        { 0u };

    bool has_res_sysmem     { false };
    bool has_res_sysmem_alt { false };
    bool has_res_vidmem     { false };
    bool has_sm_md          { false };
    bool has_res_dc         { false };
    bool has_res_storage    { false };
    bool has_vm_res         { false };
    bool has_surf_geom      { false };
    bool has_surf_id        { false };
    bool surf_via_getters   { false };
};

struct FieldCandList {
    uint32_t offs[kMaxSurfCands] {};
    uint32_t count { 0u };
    bool     overflow { false };

    void clear() {
        count = 0u;
        overflow = false;
    }

    void push(uint32_t off) {
        if (count < kMaxSurfCands) {
            offs[count++] = off;
        } else {
            overflow = true;
        }
    }

    bool contains(uint32_t off) const {
        for (uint32_t i = 0u; i < count; ++i) {
            if (offs[i] == off) return true;
        }
        return false;
    }

    void intersect_with(const FieldCandList &other) {
        uint32_t out = 0u;
        for (uint32_t i = 0u; i < count; ++i) {
            if (other.contains(offs[i])) {
                offs[out++] = offs[i];
            }
        }
        count = out;
        overflow = overflow || other.overflow;
    }
};

struct SurfGeomCandState {
    uint32_t      obsCount { 0u };
    uint32_t      firstW   { 0u };
    uint32_t      firstH   { 0u };
    uint32_t      firstBpr { 0u };
    FieldCandList wCands   {};
    FieldCandList hCands   {};
    FieldCandList bprCands {};
};

struct SurfIdCandState {
    uint32_t      obsCount { 0u };
    uint32_t      firstId  { 0u };
    FieldCandList idCands  {};
};

constexpr bool class_size_sane(uint32_t sz) {
    return sz >= kMinClassSize && sz <= kMaxClassSize && (sz & 7u) == 0u;
}

// Reader concept R required by GarnetOffsetProber methods:
//   bool rd64(uint64_t addr, uint64_t *out) const;
//   bool rd32(uint64_t addr, uint32_t *out) const;
//   bool is_kptr(uint64_t ptr) const;
//   bool is_sysmem(uint64_t ptr) const;
//   bool is_vidmem(uint64_t ptr) const;
//   bool is_md(uint64_t ptr) const;
//   bool is_iosurface(uint64_t ptr) const;
//   bool is_resource2(uint64_t ptr) const;
//   bool is_accel(uint64_t ptr) const;
struct GarnetOffsetProber {
    ProbeState        state          { ProbeState::kUnprobed };
    ProbeField        fail_field     { ProbeField::kNone };
    uint32_t          fail_matches   { 0u };
    DiscoveredOffsets off            {};
    SurfGeomCandState geom_cands     {};
    SurfIdCandState   id_cands       {};

    ProbeState get_state() const {
        return static_cast<ProbeState>(
            __atomic_load_n(reinterpret_cast<const uint8_t *>(&state), __ATOMIC_ACQUIRE));
    }

    void set_state(ProbeState s) {
        __atomic_store_n(reinterpret_cast<uint8_t *>(&state),
                         static_cast<uint8_t>(s), __ATOMIC_RELEASE);
    }

    bool is_failed() const { return get_state() == ProbeState::kFailed; }
    bool is_valid() const  { return get_state() == ProbeState::kValid; }
    bool is_usable() const { return get_state() != ProbeState::kFailed; }

    bool fail(ProbeField field, uint32_t matches) {
        if (get_state() != ProbeState::kFailed) {
            fail_field = field;
            fail_matches = matches;
            set_state(ProbeState::kFailed);
        }
        return false;
    }

    void refresh_state() {
        if (get_state() == ProbeState::kFailed) return;
        // Core IOAcceleratorFamily2 pointer offsets alone prove safe VRAM takeover
        // (preventing chicken-and-egg deadlock with handle_import which feeds
        // secondary 2-surface IOSurface geometry/ID verification).
        const bool ptrsReady = off.has_res_sysmem && off.has_res_vidmem &&
                               off.has_sm_md && off.has_res_dc && off.has_vm_res;
        if (ptrsReady) {
            set_state(ProbeState::kValid);
        } else if (off.has_res_sysmem || off.has_res_vidmem || off.has_sm_md ||
                   off.has_res_dc || off.has_vm_res || geom_cands.obsCount > 0u) {
            set_state(ProbeState::kProbing);
        }
    }

    void mark_surf_getters_available() {
        if (get_state() == ProbeState::kFailed) return;
        off.surf_via_getters = true;
        off.has_surf_geom = true;
        off.has_surf_id = true;
        refresh_state();
    }

    template <class R, class Pred>
    static uint32_t scan_unique_ptr(const R &r, uint64_t objAddr, uint32_t objSize,
                                    uint32_t startOff, uint32_t endOff,
                                    Pred pred, uint32_t *outOff, uint64_t *outPtr) {
        if (outOff) *outOff = 0u;
        if (outPtr) *outPtr = 0ull;
        if (endOff > objSize || startOff + 8u > endOff) return 0u;
        uint32_t matches = 0u;
        uint32_t hitOff = 0u;
        uint64_t hitPtr = 0ull;
        for (uint32_t cur = startOff; cur + 8u <= endOff; cur += 8u) {
            uint64_t val = 0ull;
            if (!r.rd64(objAddr + cur, &val) || !r.is_kptr(val)) continue;
            if (pred(val)) {
                ++matches;
                if (matches == 1u) {
                    hitOff = cur;
                    hitPtr = val;
                }
            }
        }
        if (matches == 1u) {
            if (outOff) *outOff = hitOff;
            if (outPtr) *outPtr = hitPtr;
        }
        return matches;
    }

    // Scan IOAccelResource2 (and attached IOAccelSysMemory / IOSurfaceDeviceCache).
    // expectSysMem/expectVidMem/expectDc distinguish IOSurface VRAM resources from
    // memoryless/minimal resources so early non-IOSurface resources stay kProbing on
    // 0 matches while >1 ambiguous matches always fail closed.
    template <class R>
    bool probe_resource(const R &r, uint64_t resAddr, uint32_t resSize,
                        uint32_t smSize, uint32_t vmSize,
                        bool expectVidMem, bool expectDc,
                        bool expectSysMem = false) {
        if (get_state() == ProbeState::kFailed) return false;
        if (!r.is_kptr(resAddr) || !class_size_sane(resSize) || !class_size_sane(smSize)) {
            return fail(ProbeField::kClassSize, 0u);
        }
        if (vmSize != 0u && !class_size_sane(vmSize)) {
            return fail(ProbeField::kClassSize, 0u);
        }
        off.res_size = resSize;
        off.sm_size = smSize;
        if (vmSize != 0u) off.vm_size = vmSize;

        // 1. off_res_vidmem inside IOAccelResource2 (scanned before off_res_sysmem so
        // dual SysMem slots are accepted ONLY on SysMem-only / paged-off resources with
        // 0 VidMemory matches, and cross-validated once the first VidMemory* appears).
        uint64_t vmAddr = 0ull;
        uint32_t vmMatches = 0u;
        if (!off.has_res_vidmem) {
            uint32_t vmOff = 0u;
            vmMatches = scan_unique_ptr(
                r, resAddr, resSize, kScanStartOff, resSize,
                [&](uint64_t p) { return r.is_vidmem(p); }, &vmOff, &vmAddr);
            if (vmMatches == 1u) {
                off.off_res_vidmem = vmOff;
                off.has_res_vidmem = true;
                // Cross-validate against any earlier dual SysMem observation:
                // _resident_mem (vmOff) cannot remain the primary off_res_sysmem.
                if (off.has_res_sysmem && off.off_res_sysmem == vmOff) {
                    if (off.has_res_sysmem_alt && off.off_res_sysmem_alt != vmOff) {
                        off.off_res_sysmem = off.off_res_sysmem_alt;
                        off.off_res_sysmem_alt = vmOff;
                    } else {
                        off.off_res_sysmem_alt = vmOff;
                        off.has_res_sysmem_alt = true;
                        off.has_res_sysmem = false;
                        off.off_res_sysmem = 0u;
                    }
                }
            } else if (vmMatches > 1u || expectVidMem) {
                return fail(ProbeField::kResVidMem, vmMatches);
            }
        } else {
            if (r.rd64(resAddr + off.off_res_vidmem, &vmAddr) &&
                r.is_kptr(vmAddr) && r.is_vidmem(vmAddr)) {
                vmMatches = 1u;
            } else {
                vmAddr = 0ull;
            }
        }

        // 2. off_res_sysmem (with generic dual-slot _sys_mem/_resident_mem/_prepared_mem support).
        uint64_t smAddr = 0ull;
        if (!off.has_res_sysmem) {
            uint32_t hitOff[3] {};
            uint64_t hitPtr[3] {};
            uint32_t m = 0u;
            for (uint32_t cur = kScanStartOff; cur + 8u <= resSize; cur += 8u) {
                if (off.has_res_vidmem && cur == off.off_res_vidmem) continue;
                uint64_t val = 0ull;
                if (!r.rd64(resAddr + cur, &val) || !r.is_kptr(val)) continue;
                if (r.is_sysmem(val)) {
                    if (m < 3u) {
                        hitOff[m] = cur;
                        hitPtr[m] = val;
                    }
                    ++m;
                }
            }
            if (m == 1u) {
                off.off_res_sysmem = hitOff[0];
                off.has_res_sysmem = true;
                smAddr = hitPtr[0];
            } else if (m == 2u && vmMatches == 0u &&
                       (hitPtr[0] == hitPtr[1] || hitOff[1] == hitOff[0] + 8u)) {
                // On SysMem-only, shortcutted, or paged-off IOAccelResource2 objects,
                // Apple may mirror IOAccelSysMemory* across (_sys_mem, _resident_mem)
                // or (_prepared_mem, _sys_mem). Record both slots and cross-validate
                // when the first IOAccelVidMemory* arrives.
                off.off_res_sysmem     = hitOff[0];
                off.off_res_sysmem_alt = hitOff[1];
                off.has_res_sysmem     = true;
                off.has_res_sysmem_alt = true;
                smAddr = hitPtr[0];
            } else if (m > 1u || expectSysMem) {
                return fail(ProbeField::kResSysMem, m);
            }
        } else {
            uint64_t cand = 0ull;
            if (r.rd64(resAddr + off.off_res_sysmem, &cand) &&
                r.is_kptr(cand) && r.is_sysmem(cand)) {
                smAddr = cand;
            } else if (off.has_res_sysmem_alt &&
                       r.rd64(resAddr + off.off_res_sysmem_alt, &cand) &&
                       r.is_kptr(cand) && r.is_sysmem(cand)) {
                smAddr = cand;
            } else if (off.has_res_vidmem &&
                       r.rd64(resAddr + off.off_res_vidmem, &cand) &&
                       r.is_kptr(cand) && r.is_sysmem(cand)) {
                smAddr = cand;
            }
        }

        // 3. off_sm_md inside IOAccelSysMemory
        if (!off.has_sm_md && smAddr != 0ull) {
            uint32_t mdOff = 0u;
            uint64_t mdAddr = 0ull;
            const uint32_t m = scan_unique_ptr(
                r, smAddr, smSize, kScanStartOff, smSize,
                [&](uint64_t p) { return r.is_md(p); }, &mdOff, &mdAddr);
            if (m == 1u) {
                off.off_sm_md = mdOff;
                off.has_sm_md = true;
            } else if (m > 1u || expectSysMem) {
                return fail(ProbeField::kSmMd, m);
            }
        }

        // 4. off_res_dc + off_dc_surf: unique non-sysmem/vidmem/accel pointer whose [0x00..0x40]
        // contains a unique IOSurface* pointer.
        if (!off.has_res_dc) {
            uint32_t dcMatches = 0u;
            uint32_t hitDcOff = 0u;
            uint32_t hitSurfOff = 0u;
            for (uint32_t cur = kScanStartOff; cur + 8u <= resSize; cur += 8u) {
                uint64_t cand = 0ull;
                if (!r.rd64(resAddr + cur, &cand) || !r.is_kptr(cand)) continue;
                if (cand == smAddr || cand == vmAddr || cand == resAddr) continue;
                if (r.is_sysmem(cand) || r.is_vidmem(cand) || r.is_accel(cand) ||
                    r.is_resource2(cand) || r.is_md(cand) || r.is_iosurface(cand)) {
                    continue;
                }
                uint32_t surfOff = 0u;
                uint64_t surfAddr = 0ull;
                const uint32_t sm = scan_unique_ptr(
                    r, cand, kDcScanEndOff + 8u, 0u, kDcScanEndOff + 8u,
                    [&](uint64_t p) { return r.is_iosurface(p); }, &surfOff, &surfAddr);
                if (sm > 1u) {
                    return fail(ProbeField::kDcSurf, sm);
                }
                if (sm == 1u) {
                    ++dcMatches;
                    if (dcMatches == 1u) {
                        hitDcOff = cur;
                        hitSurfOff = surfOff;
                    }
                }
            }
            if (dcMatches == 1u) {
                off.off_res_dc = hitDcOff;
                off.off_dc_surf = hitSurfOff;
                off.has_res_dc = true;
            } else if (dcMatches > 1u || expectDc) {
                return fail(ProbeField::kResDc, dcMatches);
            }
        }

        refresh_state();
        return true;
    }

    // Discover optional storage-resource link on client IOSurface wrapper resources
    // (resType=0x82 points to its shared 0xC0 IOAccelResource2* storage object).
    // Returns false ONLY on fail-closed ambiguity (>1 matches) or invalid bounds;
    // sets *outStorageAddr to 0 for non-wrapper resources.
    template <class R>
    bool probe_storage_wrapper(const R &r, uint64_t resAddr, uint32_t resSize,
                               uint64_t *outStorageAddr) {
        if (outStorageAddr) *outStorageAddr = 0ull;
        if (get_state() == ProbeState::kFailed) return false;
        if (!r.is_kptr(resAddr) || !class_size_sane(resSize)) {
            return fail(ProbeField::kClassSize, 0u);
        }
        if (off.has_res_storage) {
            uint64_t p = 0ull;
            if (r.rd64(resAddr + off.off_res_storage, &p) &&
                r.is_kptr(p) && p != resAddr && r.is_resource2(p)) {
                if (outStorageAddr) *outStorageAddr = p;
            }
            return true;
        }
        uint32_t storOff = 0u;
        uint64_t storPtr = 0ull;
        const uint32_t m = scan_unique_ptr(
            r, resAddr, resSize, kScanStartOff, resSize,
            [&](uint64_t p) { return p != resAddr && r.is_resource2(p); },
            &storOff, &storPtr);
        if (m == 1u) {
            off.off_res_storage = storOff;
            off.has_res_storage = true;
            if (outStorageAddr) *outStorageAddr = storPtr;
            return true;
        }
        if (m > 1u) {
            return fail(ProbeField::kResStorage, m);
        }
        return true;
    }

    // Scan IOAccelVidMemory for unique IOAccelResource2* back-pointer.
    template <class R>
    bool probe_vidmem(const R &r, uint64_t vmAddr, uint32_t vmSize) {
        if (get_state() == ProbeState::kFailed) return false;
        if (!r.is_kptr(vmAddr) || !class_size_sane(vmSize)) {
            return fail(ProbeField::kClassSize, 0u);
        }
        off.vm_size = vmSize;
        if (off.has_vm_res) {
            refresh_state();
            return true;
        }
        uint32_t resOff = 0u;
        uint64_t resPtr = 0ull;
        const uint32_t m = scan_unique_ptr(
            r, vmAddr, vmSize, kScanStartOff, vmSize,
            [&](uint64_t p) { return r.is_resource2(p); }, &resOff, &resPtr);
        if (m != 1u) return fail(ProbeField::kVmRes, m);
        off.off_vm_res = resOff;
        off.has_vm_res = true;
        refresh_state();
        return true;
    }

    template <class R>
    static void scan_u32_slots(const R &r, uint64_t objAddr, uint32_t objSize,
                               uint32_t target, FieldCandList &out) {
        out.clear();
        for (uint32_t cur = kScanStartOff; cur + 4u <= objSize; cur += 4u) {
            uint32_t v = 0u;
            if (!r.rd32(objAddr + cur, &v)) continue;
            if (v == target) {
                out.push(cur);
            }
        }
    }

    // Two-surface distinct-geometry cross-verification for IOSurface (width, height, bpr).
    template <class R>
    bool probe_iosurface_geom(const R &r, uint64_t surfAddr, uint32_t surfSize,
                              uint32_t width, uint32_t height, uint32_t bpr) {
        if (get_state() == ProbeState::kFailed) return false;
        if (off.surf_via_getters || off.has_surf_geom) {
            refresh_state();
            return true;
        }
        if (!r.is_kptr(surfAddr) || !class_size_sane(surfSize) ||
            width == 0u || height == 0u || bpr < width) {
            return fail(ProbeField::kSurfGeom, 0u);
        }
        off.surf_size = surfSize;

        FieldCandList curW {}, curH {}, curBpr {};
        scan_u32_slots(r, surfAddr, surfSize, width, curW);
        scan_u32_slots(r, surfAddr, surfSize, height, curH);
        scan_u32_slots(r, surfAddr, surfSize, bpr, curBpr);

        if (curW.count == 0u || curH.count == 0u || curBpr.count == 0u ||
            curW.overflow || curH.overflow || curBpr.overflow) {
            return fail(ProbeField::kSurfGeom, 0u);
        }

        if (geom_cands.obsCount == 0u) {
            geom_cands.obsCount = 1u;
            geom_cands.firstW = width;
            geom_cands.firstH = height;
            geom_cands.firstBpr = bpr;
            geom_cands.wCands = curW;
            geom_cands.hCands = curH;
            geom_cands.bprCands = curBpr;
            refresh_state();
            return true;
        }

        // Wait until a surface with distinct geometry arrives before latching or failing.
        if (width == geom_cands.firstW || height == geom_cands.firstH || bpr == geom_cands.firstBpr) {
            return true;
        }

        geom_cands.wCands.intersect_with(curW);
        geom_cands.hCands.intersect_with(curH);
        geom_cands.bprCands.intersect_with(curBpr);
        geom_cands.obsCount = 2u;

        if (geom_cands.wCands.count != 1u) {
            return fail(ProbeField::kSurfGeom, geom_cands.wCands.count);
        }
        if (geom_cands.hCands.count != 1u) {
            return fail(ProbeField::kSurfGeom, geom_cands.hCands.count);
        }
        if (geom_cands.bprCands.count != 1u) {
            return fail(ProbeField::kSurfGeom, geom_cands.bprCands.count);
        }

        const uint32_t ow = geom_cands.wCands.offs[0];
        const uint32_t oh = geom_cands.hCands.offs[0];
        const uint32_t ob = geom_cands.bprCands.offs[0];
        if (ow == oh || ow == ob || oh == ob) {
            return fail(ProbeField::kSurfGeom, 2u);
        }

        off.off_surf_w = ow;
        off.off_surf_h = oh;
        off.off_surf_bpr = ob;
        off.has_surf_geom = true;
        refresh_state();
        return true;
    }

    // Two-surface distinct-ID cross-verification for IOSurfaceID field.
    template <class R>
    bool probe_iosurface_id(const R &r, uint64_t surfAddr, uint32_t surfSize, uint32_t surfId) {
        if (get_state() == ProbeState::kFailed) return false;
        if (off.surf_via_getters || off.has_surf_id) return true;
        if (!r.is_kptr(surfAddr) || !class_size_sane(surfSize) || surfId == 0u) {
            return fail(ProbeField::kSurfId, 0u);
        }
        off.surf_size = surfSize;

        FieldCandList curId {};
        scan_u32_slots(r, surfAddr, surfSize, surfId, curId);
        if (curId.count == 0u || curId.overflow) {
            return fail(ProbeField::kSurfId, 0u);
        }

        if (id_cands.obsCount == 0u) {
            id_cands.obsCount = 1u;
            id_cands.firstId = surfId;
            id_cands.idCands = curId;
            return true;
        }

        if (surfId == id_cands.firstId) {
            return true;
        }

        id_cands.idCands.intersect_with(curId);
        id_cands.obsCount = 2u;
        if (id_cands.idCands.count != 1u) {
            return fail(ProbeField::kSurfId, id_cands.idCands.count);
        }
        off.off_surf_id = id_cands.idCands.offs[0];
        off.has_surf_id = true;
        return true;
    }
};

} // namespace garnet_ioaccel
