//
//  native_metal_pure.h - pure decisions shared by GarnetAccelLink and host tests:
//  IOAccelConfig contents and static check, stamp-page and task-window rules, factory mask,
//  virtual-hook rate limiting and output-pointer validation, Ready latch, and native_open_verdict.
//
#pragma once
#include <stdint.h>
#include "../GarnetMetalOps.h"
#include "garnet_boot_default_pure.h"

namespace garnetmetal {

// ---- return codes (IOReturn values; static_assert'ed in GarnetAccelLink.cpp) ----------------------------------------------
constexpr uint32_t kOk = 0u, kBadArg = 0xe00002c2u, kNotFound = 0xe00002f0u, kUnsupported = 0xe00002c7u, kNotReady = 0xe00002d8u,
                   kExclusive = 0xe00002c5u, kBusy = 0xe00002d5u, kNoMemory = 0xe00002bdu;

// ---- IOAccelConfig --------------------------------------------------------------------------------------------------------
// Matches AppleParavirtAccelerator::populateAccelConfig (12 stores), leaving untouched family defaults (+0x4c/+0x50/+0x54)
// intact so IOSurfaceRoot::updateLimits never observes zero minimums. +0x47 starts at 0 and is armed during pre_register.
constexpr uint32_t kCfgBytes = 0x90u;
enum : uint32_t { kOffName = 0x00, kOffF0 = 0x08, kOffF1 = 0x0c, kOffF2 = 0x14, kOffF3 = 0x20, kOffF4 = 0x28, kOffLim30 = 0x30, kOffLim32 = 0x32,
                  kOffPipeUC = 0x47, kOffLim4c = 0x4c, kOffLim50 = 0x50, kOffLim54 = 0x54, kOffF5c = 0x5c, kOffF64 = 0x64, kOffF68 = 0x68, kOffF88 = 0x88 };
struct CfgStore { uint32_t off; uint8_t width; uint64_t value; };   // width 0 = the name pointer
constexpr CfgStore kCfgStores[12] = {
    { kOffName,   0, 0 },
    { kOffF0,     4, 0x480000ull },
    { kOffF64,    4, 2ull },
    { kOffF1,     8, 7ull },
    { kOffF2,     8, 0x2000000000ull },
    { kOffF3,     8, 0x40000000ull },
    { kOffF4,     8, 0x100000000008ull },
    { kOffLim30,  4, 0x40004000ull },         // +0x30 = 0x4000 (u16), +0x32 = 0x4000 (u16)
    { kOffPipeUC, 1, 0ull },                  // starts disarmed; armed during pre_register when display is active
    { kOffF68,    8, 0x10000000aull },
    { kOffF88,    8, 0ull },
    { kOffF5c,    4, 4ull },
};
inline void st_le(uint8_t *cfg, uint32_t off, uint8_t width, uint64_t v) { for (uint8_t i = 0; i < width; ++i) cfg[off + i] = (uint8_t)(v >> (8u * i)); }
inline uint64_t ld_le(const uint8_t *p, uint8_t width) { uint64_t v = 0; for (uint8_t i = 0; i < width; ++i) v |= (uint64_t)p[i] << (8u * i); return v; }
inline void config_fill(uint8_t *cfg, uint64_t namePtr) {
    for (const CfgStore &s : kCfgStores) {
        if (s.width == 0) st_le(cfg, s.off, 8, namePtr);
        else st_le(cfg, s.off, s.width, s.value);
    }
}
enum ConfigVerdict : uint32_t { kCfgOk = 0, kCfgNoName = 1, kCfgLimit30 = 2, kCfgLimit32 = 3, kCfgLimit4c = 4, kCfgLimit50 = 5, kCfgLimit54 = 6, kCfgPipeUC = 7 };
// All five surface limits non-zero, name set, type-4 pipe enable clear before arming.
inline ConfigVerdict config_check(const uint8_t *cfg) {
    if (ld_le(cfg + kOffName, 8) == 0)  return kCfgNoName;
    if (ld_le(cfg + kOffLim30, 2) == 0) return kCfgLimit30;
    if (ld_le(cfg + kOffLim32, 2) == 0) return kCfgLimit32;
    if (ld_le(cfg + kOffLim4c, 4) == 0) return kCfgLimit4c;
    if (ld_le(cfg + kOffLim50, 4) == 0) return kCfgLimit50;
    if (ld_le(cfg + kOffLim54, 4) == 0) return kCfgLimit54;
    if (cfg[kOffPipeUC] != 0)           return kCfgPipeUC;
    return kCfgOk;
}
// Fills a local copy first and copies back only on kCfgOk so a refusal leaves family defaults untouched.
inline int config_populate(uint8_t *cfg, uint32_t bytes, uint64_t namePtr) {
    if (!cfg || bytes != kCfgBytes || namePtr == 0) return 1;
    uint8_t work[kCfgBytes];
    for (uint32_t i = 0; i < kCfgBytes; ++i) work[i] = cfg[i];
    config_fill(work, namePtr);
    const ConfigVerdict v = config_check(work);
    if (v != kCfgOk) return (int)(10u + (uint32_t)v);
    for (uint32_t i = 0; i < kCfgBytes; ++i) cfg[i] = work[i];
    return 0;
}

// ---- the stamp page -------------------------------------------------------------------------------------------------------
constexpr uint32_t kStampBytes = 0x1000u;
constexpr uint64_t kStampPhysMask = 0xFFFFFFFFFF000ull;      // 4 KiB aligned, below 2^52
inline bool stamp_page_ok(uint64_t phys, uint64_t seg, uint64_t len) { return phys != 0 && seg >= kStampBytes && len >= kStampBytes && (phys & 0xfffull) == 0 && (phys & ~kStampPhysMask) == 0; }

// ---- the task VA window ---------------------------------------------------------------------------------------------------
constexpr uint64_t kTaskVaSize = 0x400000000ull, kTaskVaReserve = 0x1000ull;
inline int task_window(uint32_t kind, uint64_t *size, uint64_t *reserve) {
    if (kind > 1 || !size || !reserve) return 1;
    *size = kTaskVaSize; *reserve = kTaskVaReserve;
    return 0;
}

// ---- factories ------------------------------------------------------------------------------------------------------------
// Default 0 (optional factories return NULL); boot-arg garnet-metal-fact=<mask> enables specific bits.
inline uint32_t factory_mask(bool argPresent, uint32_t argValue) { return argPresent ? (argValue & GARNET_FACT_ALL) : 0u; }

// ---- the generic virtual hook ---------------------------------------------------------------------------------------------
constexpr uint64_t kKernelMin = 0xFFFF800000000000ull;
constexpr uint32_t kVhookLogFirst = 4u, kVhookLogEvery = 4096u, kVhookSlots = 32u;
struct VhookCounts { uint32_t key[kVhookSlots]; uint32_t n[kVhookSlots]; };   // key 0 = free; last entry is shared overflow bucket
inline uint32_t vhook_count(VhookCounts &t, uint32_t cls, uint32_t slot) {
    const uint32_t key = 0x80000000u | ((cls & 0x7fffu) << 16) | (slot & 0xffffu);
    for (uint32_t i = 0; i + 1u < kVhookSlots; ++i) {
        uint32_t k = __atomic_load_n(&t.key[i], __ATOMIC_ACQUIRE);
        if (k == 0u) {
            uint32_t exp = 0u;
            if (__atomic_compare_exchange_n(&t.key[i], &exp, key, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) k = key; else k = exp;
        }
        if (k == key) return __atomic_add_fetch(&t.n[i], 1u, __ATOMIC_RELAXED);
    }
    return __atomic_add_fetch(&t.n[kVhookSlots - 1u], 1u, __ATOMIC_RELAXED);
}
enum VhookLog : uint32_t { kVhLogNone = 0, kVhLogFull = 1, kVhLogCount = 2 };
inline uint32_t vhook_log_kind(uint32_t n) { return n <= kVhookLogFirst ? kVhLogFull : (n % kVhookLogEvery == 0u ? kVhLogCount : kVhLogNone); }

inline bool vhook_ptr_ok(uint64_t p, uint32_t align, uint64_t kmin) { return p != 0 && (p % align) == 0 && p >= kmin; }
inline int vhook_handle(uint32_t mask, uint32_t cls, uint32_t slot, const uint64_t *args, uint32_t nargs, uint64_t *ret, uint64_t kmin) {
    if (!args || !ret || nargs > 6u) return 0;
    if (cls == GARNET_VC_VIDMEMORY && (mask & GARNET_FACT_VIDMEMORY) != 0u) {
        if (slot == 43u && nargs == 2u && vhook_ptr_ok(args[1], 8u, kmin)) { *(volatile uint64_t *)(uintptr_t)args[1] = 0; *ret = 0; return 1; }
        if (slot == 61u && nargs == 0u) { *ret = 1; return 1; }
        return 0;
    }
    if (cls == GARNET_VC_RESOURCE && (mask & GARNET_FACT_RESOURCE) != 0u) {
        if ((slot == 60u || slot == 61u) && nargs == 3u && vhook_ptr_ok(args[2], 4u, kmin)) { *(volatile uint32_t *)(uintptr_t)args[2] = 0; *ret = 0; return 1; }
        if (slot == 62u && nargs == 2u && vhook_ptr_ok(args[0], 8u, kmin) && vhook_ptr_ok(args[1], 8u, kmin) && args[0] != args[1]) {
            *(volatile uint64_t *)(uintptr_t)args[0] = 0; *(volatile uint64_t *)(uintptr_t)args[1] = 0; *ret = 0; return 1;
        }
        return 0;
    }
    return 0;
}

// ---- the Ready property ---------------------------------------------------------------------------------------------------
// Published on GarnetAccelerator: 1 while native path is usable, sticky 0 once GPU is declared HUNG this boot.
constexpr uint32_t kReadyYes = 1u, kReadyNo = 0u;
constexpr uint32_t ready_at_publish(bool stickyNo, bool hungNow) { return (stickyNo || hungNow) ? kReadyNo : kReadyYes; }
constexpr bool ready_sticky_after(bool stickyNo, bool hangEvent) { return stickyNo || hangEvent; }

// ---- the ops table's identity ---------------------------------------------------------------------------------------------
constexpr uint32_t kOpsFlags = GARNET_METAL_F_SOFTWARE_ONLY;
constexpr uint64_t kOpsCaps = GARNET_CAP_VHOOK | GARNET_CAP_NATIVE_OPEN | GARNET_CAP_PRE_REGISTER | GARNET_CAP_TELEMETRY | GARNET_CAP_TELEMETRY_V2;

// ---- native_open (ops ABI 3+): 'GRNT' user-client route on GarnetAccelerator ----------------------------------------------
// Returns an IOReturn (kOk = 0), never a bool. Order: type, live device, accelerator identity, active link.
constexpr uint32_t native_open_verdict(bool typeIsRDNA4N, bool deviceLive, bool accelIsRegistered, bool linkLive) {
    return !typeIsRDNA4N ? kUnsupported : !deviceLive ? kNotReady : !accelIsRegistered ? kBadArg : !linkLive ? kNotReady : kOk;
}

// Single-descriptor (~4 GiB) and composite buffer ceilings derived from the live VRAM pool and app budget.
constexpr uint64_t kMaxSingleBuffer = 0xFFFFFFFCull;
constexpr uint64_t max_buffer_bytes(uint64_t largestPool) {
    return largestPool < kMaxSingleBuffer ? largestPool : kMaxSingleBuffer;
}
constexpr uint64_t composite_max_buffer_bytes(uint64_t largestPool, uint64_t appBudget) {
    const uint64_t single = max_buffer_bytes(largestPool);
    const uint64_t capped = largestPool < appBudget ? largestPool : appBudget;
    return capped > single ? capped : single;
}

// AppleGVA IORegistry advertisement: default ON unless garnet-gva=0 disables it
// (garnet-gva=1 remains accepted). Published only when VCN 5.0 is usable, VT is enabled,
// and the GPU is healthy.
constexpr uint32_t kGvaRendererId = 0x01020000u;
constexpr uint32_t kGvaRendererSubId = 3u;
// HEVC profile_idc (1=Main, 2=Main10, 3=MainStillPicture) and general_level_idc (30 * level).
constexpr uint32_t kGvaHevcDecodeProfiles[3] = { 1u, 2u, 3u };
constexpr uint32_t kGvaHevcEncodeProfiles[2] = { 1u, 2u };
constexpr uint32_t kGvaHevcMaxDecodeLevel    = 186u; // Level 6.2
constexpr uint32_t kGvaHevcMaxEncodeLevel    = 183u; // Level 6.1
constexpr uint32_t kGvaEncodeQualityRating   = 50u;
constexpr uint32_t kGvaEncodeVtRating        = 350u;
constexpr bool gva_boot_enabled(bool present, uint32_t value) {
    return garnetboot::on_unless_zero(present, value);
}
constexpr bool gva_publish_enabled(bool gvaEnabled, uint32_t vcnSubmitMask, bool vtEnabled, bool hungNow) {
    return gvaEnabled && (vcnSubmitMask != 0u) && vtEnabled && !hungNow;
}

} // namespace garnetmetal
