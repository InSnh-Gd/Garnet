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

// Pure x86-64 decoder for simple const leaf field getters (e.g. IOSurface::getWidth/
// getHeight/getBytesPerRow/getSurfaceID):
//   [endbr64] [push rbp; mov rbp, rsp] movl/movq disp8|disp32(%rdi), %eax/%rax [pop rbp] ret
// Returns true and writes *outOff and *outWidthBytes (4 or 8) iff the stub matches.
inline bool decode_x86_this_field_getter(const uint8_t *code, size_t codeLen,
                                         uint32_t *outOff, uint32_t *outWidthBytes) {
    if (outOff) *outOff = 0u;
    if (outWidthBytes) *outWidthBytes = 0u;
    if (!code || codeLen < 4u) return false;

    size_t i = 0u;
    if (codeLen >= 4u && code[0] == 0xF3u && code[1] == 0x0Fu &&
        code[2] == 0x1Eu && code[3] == 0xFAu) {
        i = 4u; // Optional CET endbr64.
    }
    bool framed = false;
    if (i + 4u <= codeLen && code[i] == 0x55u && code[i + 1u] == 0x48u &&
        code[i + 2u] == 0x89u && code[i + 3u] == 0xE5u) {
        framed = true;
        i += 4u;
    }

    uint32_t widthBytes = 4u;
    if (i < codeLen && code[i] == 0x48u) {
        widthBytes = 8u;
        ++i;
    }
    if (i + 2u > codeLen || code[i] != 0x8Bu) return false;
    const uint8_t modrm = code[i + 1u];
    i += 2u;

    int32_t disp = 0;
    if (modrm == 0x47u) {
        if (i + 1u > codeLen) return false;
        disp = static_cast<int8_t>(code[i]);
        i += 1u;
    } else if (modrm == 0x87u) {
        if (i + 4u > codeLen) return false;
        const uint32_t raw = static_cast<uint32_t>(code[i]) |
                             (static_cast<uint32_t>(code[i + 1u]) << 8) |
                             (static_cast<uint32_t>(code[i + 2u]) << 16) |
                             (static_cast<uint32_t>(code[i + 3u]) << 24);
        disp = static_cast<int32_t>(raw);
        i += 4u;
    } else {
        return false;
    }
    if (disp < 0 || static_cast<uint32_t>(disp) >= kMaxClassSize) return false;

    if (framed) {
        if (i + 2u > codeLen || code[i] != 0x5Du || code[i + 1u] != 0xC3u) return false;
    } else {
        if (i + 1u > codeLen || code[i] != 0xC3u) return false;
    }

    if (outOff) *outOff = static_cast<uint32_t>(disp);
    if (outWidthBytes) *outWidthBytes = widthBytes;
    return true;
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
    uint32_t res_size            { 0u };
    uint32_t vm_size             { 0u };
    uint32_t sm_size             { 0u };
    uint32_t surf_size           { 0u };

    uint32_t off_res_sysmem      { 0u };
    uint32_t off_res_sysmem_alt  { 0u };
    uint32_t off_res_sysmem_alt2 { 0u };
    uint32_t off_res_vidmem      { 0u };
    uint32_t off_res_vidmem_alt  { 0u };
    uint32_t off_sm_md           { 0u };
    uint32_t off_res_dc          { 0u };
    uint32_t off_dc_surf         { 0u };
    uint32_t off_res_storage     { 0u };
    uint32_t off_res_accel       { 0u };
    uint32_t off_vm_res          { 0u };

    uint32_t off_surf_w          { 0u };
    uint32_t off_surf_h          { 0u };
    uint32_t off_surf_bpr        { 0u };
    uint32_t off_surf_id         { 0u };

    bool has_res_sysmem      { false };
    bool has_res_sysmem_alt  { false };
    bool has_res_sysmem_alt2 { false };
    bool has_res_vidmem      { false };
    bool has_res_vidmem_alt  { false };
    bool has_sm_md           { false };
    bool has_res_dc          { false };
    bool has_res_storage     { false };
    bool has_res_accel       { false };
    bool has_vm_res          { false };
    bool has_surf_geom       { false };
    bool has_surf_id         { false };
    bool surf_via_getters    { false };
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

    // Latch verified IOSurface offsets decoded directly from Tier 1 BootKC getters.
    bool latch_surf_offsets_from_getters(uint32_t surfSize,
                                         uint32_t offW, uint32_t offH,
                                         uint32_t offBpr, uint32_t offId) {
        if (get_state() == ProbeState::kFailed) return false;
        if (!class_size_sane(surfSize)) return false;
        auto ok_off = [&](uint32_t o) {
            return o >= kScanStartOff && (o & 3u) == 0u && o + 4u <= surfSize;
        };
        if (!ok_off(offW) || !ok_off(offH) || !ok_off(offBpr) || !ok_off(offId)) return false;
        if (offW == offH || offW == offBpr || offH == offBpr ||
            offId == offW || offId == offH || offId == offBpr) {
            return false;
        }
        off.surf_size = surfSize;
        off.off_surf_w = offW;
        off.off_surf_h = offH;
        off.off_surf_bpr = offBpr;
        off.off_surf_id = offId;
        off.has_surf_geom = true;
        off.has_surf_id = true;
        off.surf_via_getters = true;
        refresh_state();
        return true;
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

    struct DedupScan {
        uint32_t totalHits    { 0u };
        uint32_t distinctPtrs { 0u };
        uint32_t hitOffs[4]   {};
        uint64_t firstPtr     { 0ull };
    };

    // Scan 8-byte aligned slots for pointers satisfying pred(val, off), distinguishing
    // identical-pointer aliasing (same object mirrored across slots, e.g. _prepared_mem
    // and _resident_mem) from distinct-object ambiguity (distinctPtrs > 1).
    template <class R, class Pred>
    static DedupScan scan_dedup_ptr(const R &r, uint64_t objAddr, uint32_t objSize,
                                    uint32_t startOff, uint32_t endOff, Pred pred) {
        DedupScan out {};
        const uint32_t limit = (endOff < objSize) ? endOff : objSize;
        for (uint32_t cur = startOff; cur + 8u <= limit; cur += 8u) {
            uint64_t val = 0ull;
            if (!r.rd64(objAddr + cur, &val)) continue;
            if (!r.is_kptr(val)) continue;
            if (!pred(val, cur)) continue;
            if (out.totalHits < 4u) out.hitOffs[out.totalHits] = cur;
            ++out.totalHits;
            if (out.distinctPtrs == 0u) {
                out.firstPtr = val;
                out.distinctPtrs = 1u;
            } else if (val != out.firstPtr) {
                ++out.distinctPtrs;
            }
        }
        return out;
    }

    // True if resAddr directly owns an IOSurfaceDeviceCache*->IOSurface*, IOAccelSysMemory*,
    // or IOAccelVidMemory* (characteristic of 0xC0 storage resources, never 0x82 client wrappers).
    template <class R>
    bool res_has_direct_backing(const R &r, uint64_t resAddr) const {
        uint64_t p = 0ull;
        if (off.has_res_dc && r.rd64(resAddr + off.off_res_dc, &p) && r.is_kptr(p) &&
            p != resAddr && !r.is_resource2(p) && !r.is_sysmem(p) && !r.is_vidmem(p)) {
            uint64_t surf = 0ull;
            if (r.rd64(p + off.off_dc_surf, &surf) && r.is_kptr(surf) && r.is_iosurface(surf)) {
                return true;
            }
        }
        if (off.has_res_sysmem && r.rd64(resAddr + off.off_res_sysmem, &p) &&
            r.is_kptr(p) && r.is_sysmem(p)) {
            return true;
        }
        if (off.has_res_sysmem_alt && r.rd64(resAddr + off.off_res_sysmem_alt, &p) &&
            r.is_kptr(p) && r.is_sysmem(p)) {
            return true;
        }
        if (off.has_res_sysmem_alt2 && r.rd64(resAddr + off.off_res_sysmem_alt2, &p) &&
            r.is_kptr(p) && r.is_sysmem(p)) {
            return true;
        }
        if (off.has_res_vidmem && r.rd64(resAddr + off.off_res_vidmem, &p) &&
            r.is_kptr(p) && (r.is_vidmem(p) || r.is_sysmem(p))) {
            return true;
        }
        if (off.has_res_vidmem_alt && r.rd64(resAddr + off.off_res_vidmem_alt, &p) &&
            r.is_kptr(p) && (r.is_vidmem(p) || r.is_sysmem(p))) {
            return true;
        }
        return false;
    }

    // Scan IOAccelResource2 (and attached IOAccelSysMemory / IOSurfaceDeviceCache).
    // expectSysMem/expectVidMem/expectDc distinguish IOSurface VRAM resources from
    // memoryless/minimal resources so early non-IOSurface resources stay kProbing on
    // 0 matches while distinct-pointer ambiguity always fails closed.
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
        // identical-pointer mirroring across (_prepared_mem, _resident_mem) on prepared
        // or mapped resources is handled generically and cross-validated against sysmem).
        uint64_t vmAddr = 0ull;
        uint32_t vmMatches = 0u;
        if (!off.has_res_vidmem) {
            const DedupScan ds = scan_dedup_ptr(
                r, resAddr, resSize, kScanStartOff, resSize,
                [&](uint64_t p, uint32_t) { return r.is_vidmem(p); });
            vmMatches = ds.totalHits;
            if (ds.distinctPtrs == 1u && ds.totalHits <= 2u) {
                if (ds.totalHits == 1u) {
                    off.off_res_vidmem = ds.hitOffs[0];
                    off.has_res_vidmem = true;
                } else {
                    // Two slots hold the exact same IOAccelVidMemory* pointer
                    // (_prepared_mem at lower offset, _resident_mem at higher offset).
                    off.off_res_vidmem_alt = ds.hitOffs[0];
                    off.off_res_vidmem     = ds.hitOffs[1];
                    off.has_res_vidmem_alt = true;
                    off.has_res_vidmem     = true;
                }
                vmAddr = ds.firstPtr;

                // Cross-validate against any earlier dual/triple SysMem observation:
                // neither _resident_mem nor _prepared_mem may remain primary off_res_sysmem.
                auto collides_vidmem = [&](uint32_t slotOff) {
                    return slotOff == off.off_res_vidmem ||
                           (off.has_res_vidmem_alt && slotOff == off.off_res_vidmem_alt);
                };
                if (off.has_res_sysmem && collides_vidmem(off.off_res_sysmem)) {
                    if (off.has_res_sysmem_alt && !collides_vidmem(off.off_res_sysmem_alt)) {
                        const uint32_t prev = off.off_res_sysmem;
                        off.off_res_sysmem = off.off_res_sysmem_alt;
                        off.off_res_sysmem_alt = prev;
                    } else if (off.has_res_sysmem_alt2 && !collides_vidmem(off.off_res_sysmem_alt2)) {
                        const uint32_t prev = off.off_res_sysmem;
                        off.off_res_sysmem = off.off_res_sysmem_alt2;
                        off.off_res_sysmem_alt2 = prev;
                    } else {
                        off.off_res_sysmem_alt = off.off_res_sysmem;
                        off.has_res_sysmem_alt = true;
                        off.has_res_sysmem = false;
                        off.off_res_sysmem = 0u;
                    }
                }
            } else if (ds.totalHits > 0u || expectVidMem) {
                return fail(ProbeField::kResVidMem, ds.totalHits);
            }
        } else {
            uint64_t cand = 0ull;
            if (r.rd64(resAddr + off.off_res_vidmem, &cand) &&
                r.is_kptr(cand) && r.is_vidmem(cand)) {
                vmAddr = cand;
                vmMatches = 1u;
            } else if (off.has_res_vidmem_alt &&
                       r.rd64(resAddr + off.off_res_vidmem_alt, &cand) &&
                       r.is_kptr(cand) && r.is_vidmem(cand)) {
                vmAddr = cand;
                vmMatches = 1u;
            } else {
                vmAddr = 0ull;
            }
        }

        // 2. off_res_sysmem (handles 1..3 identical IOAccelSysMemory* mirror slots across
        // _prepared_mem/_sys_mem/_resident_mem while failing closed on any >=2 distinct pointers).
        uint64_t smAddr = 0ull;
        if (!off.has_res_sysmem) {
            const DedupScan ds = scan_dedup_ptr(
                r, resAddr, resSize, kScanStartOff, resSize,
                [&](uint64_t p, uint32_t cur) {
                    if (off.has_res_vidmem && cur == off.off_res_vidmem) return false;
                    if (off.has_res_vidmem_alt && cur == off.off_res_vidmem_alt) return false;
                    return r.is_sysmem(p);
                });
            if (ds.distinctPtrs == 1u && ds.totalHits == 1u) {
                off.off_res_sysmem = ds.hitOffs[0];
                off.has_res_sysmem = true;
                smAddr = ds.firstPtr;
            } else if (ds.distinctPtrs == 1u && ds.totalHits == 2u && vmMatches == 0u) {
                // Identical IOAccelSysMemory* mirrored across (_sys_mem, _resident_mem)
                // when adjacent, or (_prepared_mem, _sys_mem) when non-adjacent.
                if (ds.hitOffs[1] == ds.hitOffs[0] + 8u) {
                    off.off_res_sysmem     = ds.hitOffs[0];
                    off.off_res_sysmem_alt = ds.hitOffs[1];
                } else {
                    off.off_res_sysmem     = ds.hitOffs[1];
                    off.off_res_sysmem_alt = ds.hitOffs[0];
                }
                off.has_res_sysmem     = true;
                off.has_res_sysmem_alt = true;
                smAddr = ds.firstPtr;
            } else if (ds.distinctPtrs == 1u && ds.totalHits == 3u && vmMatches == 0u) {
                // Prepared SysMem-only resource mirroring identical IOAccelSysMemory* across
                // (_prepared_mem, _sys_mem, _resident_mem): middle slot is primary _sys_mem.
                off.off_res_sysmem_alt2 = ds.hitOffs[0];
                off.off_res_sysmem      = ds.hitOffs[1];
                off.off_res_sysmem_alt  = ds.hitOffs[2];
                off.has_res_sysmem      = true;
                off.has_res_sysmem_alt  = true;
                off.has_res_sysmem_alt2 = true;
                smAddr = ds.firstPtr;
            } else if (ds.totalHits > 0u || expectSysMem) {
                return fail(ProbeField::kResSysMem, ds.totalHits);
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
            } else if (off.has_res_sysmem_alt2 &&
                       r.rd64(resAddr + off.off_res_sysmem_alt2, &cand) &&
                       r.is_kptr(cand) && r.is_sysmem(cand)) {
                smAddr = cand;
            } else if (off.has_res_vidmem &&
                       r.rd64(resAddr + off.off_res_vidmem, &cand) &&
                       r.is_kptr(cand) && r.is_sysmem(cand)) {
                smAddr = cand;
            } else if (off.has_res_vidmem_alt &&
                       r.rd64(resAddr + off.off_res_vidmem_alt, &cand) &&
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
        // contains a unique IOSurface* pointer (dedup identical dc ptrs; fail closed on distinct).
        if (!off.has_res_dc) {
            uint32_t dcTotalHits = 0u;
            uint32_t dcDistinct = 0u;
            uint64_t dcFirstPtr = 0ull;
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
                    ++dcTotalHits;
                    if (dcDistinct == 0u) {
                        dcFirstPtr = cand;
                        dcDistinct = 1u;
                        hitDcOff = cur;
                        hitSurfOff = surfOff;
                    } else if (cand != dcFirstPtr) {
                        ++dcDistinct;
                    }
                }
            }
            if (dcDistinct == 1u && dcTotalHits <= 2u) {
                off.off_res_dc = hitDcOff;
                off.off_dc_surf = hitSurfOff;
                off.has_res_dc = true;
            } else if (dcTotalHits > 0u || expectDc) {
                return fail(ProbeField::kResDc, dcTotalHits);
            }
        }

        // 5. Optional off_res_accel: unique IOGraphicsAccelerator2* owner pointer inside IOAccelResource2.
        if (!off.has_res_accel) {
            uint32_t accOff = 0u;
            uint64_t accPtr = 0ull;
            if (scan_unique_ptr(r, resAddr, resSize, kScanStartOff, resSize,
                                [&](uint64_t p) { return r.is_accel(p); }, &accOff, &accPtr) == 1u) {
                off.off_res_accel = accOff;
                off.has_res_accel = true;
            }
        }

        refresh_state();
        return true;
    }

    // Discover optional storage-resource link on client IOSurface wrapper resources
    // (resType=0x82 points to its shared 0xC0 IOAccelResource2* storage object).
    // Distinguishes storage links from both intrusive doubly-linked list links
    // (IOAccelResourceList next/prev) and client-wrapper TAILQ links (0xC0->B1, B1->B2)
    // by requiring resAddr to have NO direct dc/sysmem/vidmem backing while the target
    // storage resource DOES own direct backing and is not a doubly-linked-list neighbor.
    // Returns false ONLY on fail-closed ambiguity (distinct storage targets) or invalid
    // bounds; sets *outStorageAddr to 0 for non-wrapper resources.
    template <class R>
    bool probe_storage_wrapper(const R &r, uint64_t resAddr, uint32_t resSize,
                               uint64_t *outStorageAddr) {
        if (outStorageAddr) *outStorageAddr = 0ull;
        if (get_state() == ProbeState::kFailed) return false;
        if (!r.is_kptr(resAddr) || !class_size_sane(resSize)) {
            return fail(ProbeField::kClassSize, 0u);
        }
        // Wait until at least one backing offset (dc/sysmem/vidmem) is known so we can
        // cleanly distinguish 0xC0 storage resources from 0x82 sibling/list pointers.
        if (!off.has_res_dc && !off.has_res_sysmem && !off.has_res_vidmem) {
            return true;
        }
        // A resource that already owns direct dc/sysmem/vidmem backing (e.g. 0xC0 storage)
        // is never a client wrapper; do not scan its list/TAILQ pointers.
        if (res_has_direct_backing(r, resAddr)) {
            return true;
        }
        if (off.has_res_storage) {
            uint64_t p = 0ull;
            if (r.rd64(resAddr + off.off_res_storage, &p) &&
                r.is_kptr(p) && p != resAddr && r.is_resource2(p) &&
                res_has_direct_backing(r, p)) {
                if (outStorageAddr) *outStorageAddr = p;
            }
            return true;
        }
        const DedupScan ds = scan_dedup_ptr(
            r, resAddr, resSize, kScanStartOff, resSize,
            [&](uint64_t p, uint32_t cur) {
                if (p == resAddr || !r.is_resource2(p)) return false;
                // Exclude intrusive doubly-linked list neighbors (next->prev==self / prev->next==self).
                // On a homogeneous IOAccelResource2* list, p's own slot at cur must also hold
                // NULL or an IOAccelResource2* (never a non-resource pointer such as
                // IOSurfaceDeviceCache* in a union slot whose adjacent +8 field is a TAILQ head).
                uint64_t back = 0ull;
                uint64_t peerSame = 0ull;
                const bool peerSlotListLike =
                    r.rd64(p + cur, &peerSame) && (peerSame == 0ull || r.is_resource2(peerSame));
                if (peerSlotListLike) {
                    if (cur + 16u <= resSize && r.rd64(p + cur + 8u, &back) && back == resAddr) {
                        return false;
                    }
                    if (cur >= kScanStartOff + 8u && r.rd64(p + cur - 8u, &back) && back == resAddr) {
                        return false;
                    }
                }
                return res_has_direct_backing(r, p);
            });
        if (ds.distinctPtrs == 1u && ds.totalHits <= 2u) {
            off.off_res_storage = ds.hitOffs[0];
            off.has_res_storage = true;
            if (outStorageAddr) *outStorageAddr = ds.firstPtr;
            return true;
        }
        if (ds.totalHits > 0u) {
            return fail(ProbeField::kResStorage, ds.totalHits);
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
    // When failOnZero==false (untrusted userspace handle_import fallback), a 0-match
    // observation returns false without mutating candidate state or poisoning kFailed.
    template <class R>
    bool probe_iosurface_geom(const R &r, uint64_t surfAddr, uint32_t surfSize,
                              uint32_t width, uint32_t height, uint32_t bpr,
                              bool failOnZero = true) {
        if (get_state() == ProbeState::kFailed) return false;
        if (off.surf_via_getters || off.has_surf_geom) {
            refresh_state();
            return true;
        }
        if (!r.is_kptr(surfAddr) || !class_size_sane(surfSize) ||
            width == 0u || height == 0u || bpr < width) {
            return failOnZero ? fail(ProbeField::kSurfGeom, 0u) : false;
        }
        off.surf_size = surfSize;

        FieldCandList curW {}, curH {}, curBpr {};
        scan_u32_slots(r, surfAddr, surfSize, width, curW);
        scan_u32_slots(r, surfAddr, surfSize, height, curH);
        scan_u32_slots(r, surfAddr, surfSize, bpr, curBpr);

        if (curW.count == 0u || curH.count == 0u || curBpr.count == 0u) {
            return failOnZero ? fail(ProbeField::kSurfGeom, 0u) : false;
        }
        if (curW.overflow || curH.overflow || curBpr.overflow) {
            // Skip noisy degenerate small-integer observations; wait for cleaner geometry.
            return true;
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
        // Also require at least one non-square surface (w != h) so width and height
        // slots never alias across two square surfaces.
        if (width == geom_cands.firstW || height == geom_cands.firstH || bpr == geom_cands.firstBpr ||
            (width == height && geom_cands.firstW == geom_cands.firstH)) {
            return true;
        }

        FieldCandList nextW = geom_cands.wCands;
        FieldCandList nextH = geom_cands.hCands;
        FieldCandList nextBpr = geom_cands.bprCands;
        nextW.intersect_with(curW);
        nextH.intersect_with(curH);
        nextBpr.intersect_with(curBpr);

        const uint32_t wc = nextW.count;
        const uint32_t hc = nextH.count;
        const uint32_t bc = nextBpr.count;
        if (wc == 0u || hc == 0u || bc == 0u) {
            if (!failOnZero) return false;
            geom_cands.wCands = nextW;
            geom_cands.hCands = nextH;
            geom_cands.bprCands = nextBpr;
            geom_cands.obsCount = 2u;
            return fail(ProbeField::kSurfGeom, 0u);
        }
        geom_cands.wCands = nextW;
        geom_cands.hCands = nextH;
        geom_cands.bprCands = nextBpr;
        geom_cands.obsCount = 2u;

        if (wc > 2u) return fail(ProbeField::kSurfGeom, wc);
        if (hc > 2u) return fail(ProbeField::kSurfGeom, hc);
        if (bc > 2u) return fail(ProbeField::kSurfGeom, bc);

        uint32_t ow = 0u, oh = 0u, ob = 0u;
        if (wc == 1u && hc == 1u && bc == 1u) {
            ow = geom_cands.wCands.offs[0];
            oh = geom_cands.hCands.offs[0];
            ob = geom_cands.bprCands.offs[0];
        } else if (wc == 2u && hc == 2u && bc == 2u) {
            // Single-plane IOSurface holds both top-level (width, height, bpr) and an
            // inline fPlanes[0] copy with identical values across all distinct 2D surfaces.
            // Prefer a unique contiguous stride-8 or stride-4 triple (ow, ow+s, ow+2s);
            // otherwise fall back to the lowest strictly ordered triple (ow < oh < ob).
            uint32_t contigHits = 0u;
            uint32_t cw = 0u, ch = 0u, cb = 0u;
            for (uint32_t si = 0u; si < 2u; ++si) {
                const uint32_t stride = (si == 0u) ? 8u : 4u;
                for (uint32_t i = 0u; i < wc; ++i) {
                    const uint32_t wOff = geom_cands.wCands.offs[i];
                    if (geom_cands.hCands.contains(wOff + stride) &&
                        geom_cands.bprCands.contains(wOff + 2u * stride)) {
                        ++contigHits;
                        cw = wOff;
                        ch = wOff + stride;
                        cb = wOff + 2u * stride;
                    }
                }
            }
            if (contigHits == 1u) {
                ow = cw;
                oh = ch;
                ob = cb;
            } else {
                // Lowest strictly ordered triple (ow < oh < ob) among the two mirrored copies.
                bool found = false;
                for (uint32_t i = 0u; i < wc && !found; ++i) {
                    for (uint32_t j = 0u; j < hc && !found; ++j) {
                        if (geom_cands.hCands.offs[j] <= geom_cands.wCands.offs[i]) continue;
                        for (uint32_t k = 0u; k < bc && !found; ++k) {
                            if (geom_cands.bprCands.offs[k] <= geom_cands.hCands.offs[j]) continue;
                            ow = geom_cands.wCands.offs[i];
                            oh = geom_cands.hCands.offs[j];
                            ob = geom_cands.bprCands.offs[k];
                            found = true;
                        }
                    }
                }
                if (!found) return fail(ProbeField::kSurfGeom, 2u);
            }
        } else {
            // Partial ambiguity (only 1 or 2 of the 3 fields duplicated) -> fail closed.
            const uint32_t badCount = (wc != 1u) ? wc : (hc != 1u) ? hc : bc;
            return fail(ProbeField::kSurfGeom, badCount);
        }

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
    // When failOnZero==false (untrusted userspace handle_import fallback), a 0-match
    // observation returns false without mutating candidate state or poisoning kFailed.
    template <class R>
    bool probe_iosurface_id(const R &r, uint64_t surfAddr, uint32_t surfSize, uint32_t surfId,
                            bool failOnZero = true) {
        if (get_state() == ProbeState::kFailed) return false;
        if (off.surf_via_getters || off.has_surf_id) return true;
        if (!r.is_kptr(surfAddr) || !class_size_sane(surfSize) || surfId == 0u) {
            return failOnZero ? fail(ProbeField::kSurfId, 0u) : false;
        }
        off.surf_size = surfSize;

        FieldCandList curId {};
        scan_u32_slots(r, surfAddr, surfSize, surfId, curId);
        if (curId.count == 0u) {
            return failOnZero ? fail(ProbeField::kSurfId, 0u) : false;
        }
        if (curId.overflow) {
            // Skip noisy small IOSurfaceID observations (e.g. id==1/2); wait for next surface.
            return true;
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

        FieldCandList nextId = id_cands.idCands;
        nextId.intersect_with(curId);
        if (nextId.count == 0u) {
            if (!failOnZero) return false;
            id_cands.idCands = nextId;
            id_cands.obsCount = 2u;
            return fail(ProbeField::kSurfId, 0u);
        }
        id_cands.idCands = nextId;
        id_cands.obsCount = 2u;
        if (id_cands.idCands.count > 2u) {
            return fail(ProbeField::kSurfId, id_cands.idCands.count);
        }
        // Accept unique match (or lowest offset if IOSurface mirrors ID into 2 identical fields).
        off.off_surf_id = id_cands.idCands.offs[0];
        off.has_surf_id = true;
        return true;
    }
};

} // namespace garnet_ioaccel
