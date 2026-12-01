//
//  pat_diag_pure.h - read-only x86_64 IA32_PAT (MSR 0x277) decoder.
//
//  Pure integer helpers shared between GarnetDriver boot diagnostics and host
//  unit tests. Never modifies MSR 0x277; reports all 8 PAT entries (PA0..PA7)
//  and whether PA6 carries Write-Combining (0x01) or was degraded (e.g. 0x06 WB).
//
#pragma once

#include <stdint.h>

namespace garnetpat {

constexpr uint32_t kIa32PatMsr = 0x277u;
constexpr uint32_t kEntryCount = 8u;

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
