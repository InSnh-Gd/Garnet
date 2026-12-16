//
//  pat_diag_pure.h - x86_64 IA32_PAT (MSR 0x277) decoder and PA6=WC patch helpers.
//
//  Pure integer helpers shared between GarnetDriver and host unit tests.
//  Reports all 8 PAT entries (PA0..PA7), decodes whether PA6 carries
//  Write-Combining (0x01), and computes bit-exact PA6=WC replacement for
//  default-ON garnet-pat-wc restoration (garnet-pat-wc=0 disables).
//
#pragma once

#include <stdint.h>

#include "garnet_boot_default_pure.h"

namespace garnetpat {

constexpr uint32_t kIa32PatMsr = 0x277u;
constexpr uint32_t kEntryCount = 8u;
constexpr uint32_t kPa6Shift   = 48u;
constexpr uint64_t kPa6Mask    = 0xFFull << kPa6Shift;

constexpr uint64_t kCr0CdBit      = 1ull << 30; // Cache Disable
constexpr uint64_t kCr0NwBit      = 1ull << 29; // Not Write-through
constexpr uint64_t kCr4PgeBit     = 1ull << 7;  // Page Global Enable
constexpr uint64_t kCr3NoFlushBit = 1ull << 63; // PCID no-flush bit on MOV to CR3

constexpr uint64_t cr0_enter_no_fill_cache(uint64_t cr0) {
    return (cr0 | kCr0CdBit) & ~kCr0NwBit;
}

constexpr bool cr4_has_pge(uint64_t cr4) {
    return (cr4 & kCr4PgeBit) != 0ull;
}

constexpr uint64_t cr4_clear_pge(uint64_t cr4) {
    return cr4 & ~kCr4PgeBit;
}

constexpr uint64_t cr3_flush_value(uint64_t cr3) {
    return cr3 & ~kCr3NoFlushBit;
}

constexpr uint8_t kMemUC  = 0x00u;  // Uncacheable
constexpr uint8_t kMemWC  = 0x01u;  // Write Combining
constexpr uint8_t kMemWT  = 0x04u;  // Write Through
constexpr uint8_t kMemWP  = 0x05u;  // Write Protected
constexpr uint8_t kMemWB  = 0x06u;  // Write Back
constexpr uint8_t kMemUCM = 0x07u;  // Uncached Minus (UC-)

constexpr uint8_t entry_raw(uint64_t msr, uint32_t idx) {
    return idx < kEntryCount ? static_cast<uint8_t>((msr >> (idx * 8u)) & 0xFFu) : 0xFFu;
}

constexpr bool entry_valid(uint8_t raw) {
    return raw == kMemUC || raw == kMemWC || raw == kMemWT ||
           raw == kMemWP || raw == kMemWB || raw == kMemUCM;
}

constexpr const char *type_name(uint8_t raw) {
    switch (raw) {
    case kMemUC:  return "UC";
    case kMemWC:  return "WC";
    case kMemWT:  return "WT";
    case kMemWP:  return "WP";
    case kMemWB:  return "WB";
    case kMemUCM: return "UC-";
    default:      return "RSVD";
    }
}

constexpr bool pa6_wc_active(uint64_t msr) {
    return entry_raw(msr, 6u) == kMemWC;
}

constexpr bool pat_wc_opt_in(bool present, uint32_t value) {
    return garnetboot::on_unless_zero(present, value);
}

// Replace only PA6 byte [55:48] with architectural WC (0x01); leaves PA0..PA5 and PA7 untouched.
constexpr uint64_t patch_pa6_wc(uint64_t msr) {
    return (msr & ~kPa6Mask) | (static_cast<uint64_t>(kMemWC) << kPa6Shift);
}

constexpr bool non_pa6_preserved(uint64_t before, uint64_t after) {
    return (before & ~kPa6Mask) == (after & ~kPa6Mask);
}

constexpr bool pa6_restore_verified(uint64_t before, uint64_t after) {
    return pa6_wc_active(after) && non_pa6_preserved(before, after);
}

// Wait-free cross-core equality check: bitwise OR equals bitwise AND across all
// cores iff every core read back the exact same 64-bit IA32_PAT MSR value.
constexpr bool all_cores_match(uint64_t afterOr, uint64_t afterAnd, uint32_t coresSeen) {
    return coresSeen > 0u && afterOr == afterAnd;
}

enum class RestoreResult : uint8_t {
    Disabled    = 0,
    Unavailable = 1,
    Restored    = 2,
    Degraded    = 3,
};

constexpr const char *restore_status(RestoreResult r, uint64_t afterMsr) {
    switch (r) {
    case RestoreResult::Unavailable:
        return "WC_RESTORE_UNAVAILABLE";
    case RestoreResult::Restored:
        return pa6_wc_active(afterMsr) ? "WC_RESTORED" : "WB_DEGRADED";
    case RestoreResult::Degraded:
        return "WB_DEGRADED";
    case RestoreResult::Disabled:
    default:
        return nullptr;
    }
}

constexpr const char *pa6_status(uint64_t msr) {
    switch (entry_raw(msr, 6u)) {
    case kMemWC:  return "wc";
    case kMemWB:  return "degraded-wb";
    case kMemUC:  return "degraded-uc";
    case kMemUCM: return "degraded-uc-";
    case kMemWT:  return "degraded-wt";
    case kMemWP:  return "degraded-wp";
    default:      return "degraded-rsvd";
    }
}

struct DecodedPat {
    uint64_t    msr;
    uint8_t     raw[kEntryCount];
    bool        pa6Wc;
    const char *status;
};

inline DecodedPat decode(uint64_t msr) {
    DecodedPat out {};
    out.msr = msr;
    for (uint32_t i = 0; i < kEntryCount; ++i) {
        out.raw[i] = entry_raw(msr, i);
    }
    out.pa6Wc = pa6_wc_active(msr);
    out.status = pa6_status(msr);
    return out;
}

} // namespace garnetpat
