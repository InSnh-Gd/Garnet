// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_native_boot_pure.h: Pure GFX12 4-level page-table encoding,
// VMID context control, fault-status decoding, and native-boot gate logic.

#pragma once

#include <stdint.h>

namespace rdna4native {

// Native-boot gate states (latched once at boot from garnet-native / stage ladder).
constexpr uint32_t kGateOff     = 0u;
constexpr uint32_t kGateOn      = 1u;
constexpr uint32_t kGateBlocked = 2u;
constexpr uint32_t kGateRefused = kGateBlocked;

// Native hardware VMID range (8..15, outside MES-reserved 1..7 and kernel 0).
constexpr uint32_t kNativeVmid = 8u;
constexpr uint32_t kVmidMin    = 8u;
constexpr uint32_t kVmidMax    = 15u;

constexpr bool vmid_ok(uint32_t vmid) {
    return vmid >= kVmidMin && vmid <= kVmidMax;
}

// 48-bit GPU virtual address space and 4 KiB page constants.
constexpr uint64_t kPage         = 4096ull;
constexpr uint32_t kPageShift    = 12u;
constexpr uint64_t kMaxPfn       = 1ull << 36;              // 2^48 / 4 KiB
constexpr uint64_t kVa48Mask     = (1ull << 48) - 1ull;
constexpr uint64_t kVaSignBit    = 1ull << 47;
constexpr uint64_t kVaHiMask     = ~kVa48Mask;

// GFX12 PDE / PTE bit layout (matches amdgpu::PTEFlags in amdgpu_ip.h).
constexpr uint64_t kPtePaMask    = 0x0000FFFFFFFFF000ull;   // bits 47:12 (4 KiB aligned, < 2^48)
constexpr uint64_t kPdeAddrMask  = kPtePaMask;
constexpr uint64_t kPteValid     = 1ull << 0;
constexpr uint64_t kPteSystem    = 1ull << 1;
constexpr uint64_t kPteSnooped   = 1ull << 2;
constexpr uint64_t kPteTmz       = 1ull << 3;
constexpr uint64_t kPteExec      = 1ull << 4;
constexpr uint64_t kPteRead      = 1ull << 5;
constexpr uint64_t kPteWrite     = 1ull << 6;
constexpr uint32_t kPteFragShift = 7u;
constexpr uint64_t kPteFragMask  = 0x1Full << kPteFragShift;
constexpr uint64_t kPteFrag2M    = 9ull << kPteFragShift;   // 2 MiB = 2^(9+12)
constexpr uint64_t kPteMtypeUC   = 2ull << 54;              // bit 55 (GFX12 MTYPE_UC = 2)
constexpr uint64_t kPtePrtGfx12  = 1ull << 56;
constexpr uint64_t kPtePrt       = kPtePrtGfx12;
constexpr uint64_t kPteDcc       = 1ull << 58;
constexpr uint64_t kPteIsPte     = 1ull << 63;

constexpr uint64_t kPteFlagsRwx  = kPteValid | kPteRead | kPteWrite | kPteExec;
constexpr uint64_t kPtePrtLeaf   = kPtePrtGfx12 | kPteSnooped | kPteSystem | kPteIsPte;

// GFX12 4-level page-table index extraction (9 bits per level: PDB2/PDB1/PDB0/PTB).
constexpr uint32_t idx_pdb2(uint64_t va) { return static_cast<uint32_t>((va >> 39) & 0x1FFu); }
constexpr uint32_t idx_pdb1(uint64_t va) { return static_cast<uint32_t>((va >> 30) & 0x1FFu); }
constexpr uint32_t idx_pdb0(uint64_t va) { return static_cast<uint32_t>((va >> 21) & 0x1FFu); }
constexpr uint32_t idx_ptb(uint64_t va)  { return static_cast<uint32_t>((va >> 12) & 0x1FFu); }

constexpr bool pa_encodable(uint64_t pa) {
    return (pa & ~kPtePaMask) == 0ull;
}

constexpr uint64_t pde_encode(uint64_t childPa) {
    if (!pa_encodable(childPa) || childPa == 0ull) return 0ull;
    return (childPa & kPdeAddrMask) | kPteValid;
}

constexpr uint64_t pte_encode(uint64_t pa, uint64_t flags) {
    if (!pa_encodable(pa)) return 0ull;
    return (pa & kPtePaMask) | (flags & ~kPtePaMask) | kPteIsPte;
}

constexpr uint64_t pte_encode_huge2m(uint64_t pa, uint64_t flags) {
    if (!pa_encodable(pa) || (pa & ((2ull << 20) - 1ull)) != 0ull) return 0ull;
    return (pa & kPtePaMask) | ((flags & ~kPtePaMask & ~kPteFragMask) | kPteFrag2M | kPteIsPte);
}

constexpr bool entry_valid(uint64_t e)   { return (e & kPteValid) != 0ull; }
constexpr bool entry_is_leaf(uint64_t e) { return (e & kPteIsPte) != 0ull; }
constexpr bool entry_is_prt(uint64_t e) {
    return (e & kPtePrt) != 0ull && (e & kPteValid) == 0ull &&
           (e & kPteIsPte) != 0ull && (e & kPtePaMask) == 0ull;
}
constexpr bool entry_is_huge2m(uint64_t e) {
    return entry_valid(e) && entry_is_leaf(e) && ((e & kPteFragMask) == kPteFrag2M);
}
constexpr uint64_t entry_pa(uint64_t e)  { return e & kPtePaMask; }

// Canonical 48-bit x86-64 / GFX12 VA helpers.
constexpr bool va_is_canonical(uint64_t va) {
    const uint64_t top = va & kVaHiMask;
    return (va & kVaSignBit) != 0ull ? (top == kVaHiMask) : (top == 0ull);
}

constexpr uint64_t va_strip(uint64_t va) {
    return va & kVa48Mask;
}

constexpr uint64_t va_canonicalize(uint64_t stripped) {
    const uint64_t low = stripped & kVa48Mask;
    return (low & kVaSignBit) != 0ull ? (low | kVaHiMask) : low;
}

// GCVM / MMVM CONTEXTn_CNTL geometry bit definitions (4-level, 9-bit blocks, 4 KiB pages, no-retry).
constexpr uint32_t kCntlEnableMask       = 1u << 0;
constexpr uint32_t kCntlDepthShift       = 1u;
constexpr uint32_t kCntlDepthMask        = 3u << kCntlDepthShift;      // bits 2:1 = 3 (4 levels: PDB2..PTB)
constexpr uint32_t kCntlDepth4Level      = 3u << kCntlDepthShift;
constexpr uint32_t kCntlBlockSizeShift   = 4u;
constexpr uint32_t kCntlBlockSizeMask    = 0xFu << kCntlBlockSizeShift; // bits 7:4 = 0 (9-bit / 4 KiB blocks)
constexpr uint32_t kCntlBlockSize4K      = 0u << kCntlBlockSizeShift;
constexpr uint32_t kCntlRetryFaultMask   = 1u << 8;                     // bit 8: must be 0 (no retry storm)

constexpr uint32_t cntl_native(uint32_t before) {
    uint32_t v = before;
    v |= kCntlEnableMask;
    v = (v & ~kCntlDepthMask) | kCntlDepth4Level;
    v = (v & ~kCntlBlockSizeMask) | kCntlBlockSize4K;
    v &= ~kCntlRetryFaultMask;
    return v;
}

constexpr bool ctx_geometry_ok(uint32_t cntl) {
    return cntl != 0xFFFFFFFFu &&
           (cntl & kCntlEnableMask) != 0u &&
           (cntl & kCntlDepthMask) == kCntlDepth4Level &&
           (cntl & kCntlBlockSizeMask) == kCntlBlockSize4K &&
           (cntl & kCntlRetryFaultMask) == 0u;
}

// GCVM_L2_PROTECTION_FAULT_STATUS_LO32 field decoding (VMID in bits 23:20).
constexpr uint32_t fault_status_vmid(uint32_t statusLo) {
    return (statusLo >> 20) & 0xFu;
}

// GCVM_L2_PROTECTION_FAULT_CNTL CRASH_ON_* bits (30:31) and
// CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE (bit 15): never run an intentional
// VM fault self-test when the CP will halt on a page fault.
constexpr uint32_t kFaultCntlCrashMask     = 0xC0000000u;
constexpr uint32_t kCpDebugHaltDisableMask = 0x00008000u;

constexpr bool fault_leg_allowed(uint32_t l2FaultCntl, uint32_t cpDebug) {
    return l2FaultCntl != 0xFFFFFFFFu && cpDebug != 0xFFFFFFFFu &&
           (l2FaultCntl & kFaultCntlCrashMask) == 0u &&
           (cpDebug & kCpDebugHaltDisableMask) != 0u;
}

// Native-boot gate decision (default ON unless garnet-native=0 disables).
constexpr uint32_t gate_decide(bool argPresent, uint32_t argVal, bool stageReady) {
    if (argPresent && argVal == 0u) return kGateOff;
    return stageReady ? kGateOn : kGateBlocked;
}

} // namespace rdna4native
