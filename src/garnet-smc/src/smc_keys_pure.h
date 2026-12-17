// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// Pure SMC key definitions, wire encoders, multi-GPU lock-free GarnetSmcOps
// binding, conflict-free fan policy, and 100 ms fan write debouncing shared
// by SMCGarnetGPU.kext and host unit tests.

#ifndef GARNET_SMC_KEYS_PURE_H
#define GARNET_SMC_KEYS_PURE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if __has_include("GarnetSmcOps.h")
#include "GarnetSmcOps.h"
#else
#include "mock_garnet_smc_ops.h"
#endif

namespace garnet_smc {

constexpr uint8_t  kSmcMaxGpus           = GARNET_SMC_MAX_GPUS; // 4 GPUs (matches GarnetInstanceRegistry)
constexpr uint64_t kFanWriteDebounceNs   = 100ull * 1000ull * 1000ull; // 100 ms
constexpr uint32_t kDefaultMaxFanRpm     = 3000u;
constexpr uint32_t kDefaultSafeFanRpm    = 1200u;
constexpr uint32_t kMaxFpe2Rpm           = 16383u;
constexpr uint32_t kInvalidSlot          = 0xFFFFFFFFu;

// Matches VirtualSMC's host-order SMC_MAKE_IDENTIFIER on little-endian x86_64.
constexpr uint32_t smc_make_key(char a, char b, char c, char d) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24u) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16u) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8u) |
           static_cast<uint32_t>(static_cast<uint8_t>(a));
}

constexpr uint32_t smc_bswap32(uint32_t v) {
    return ((v & 0x000000FFu) << 24u) |
           ((v & 0x0000FF00u) << 8u) |
           ((v & 0x00FF0000u) >> 8u) |
           ((v & 0xFF000000u) >> 24u);
}

// Matches VirtualSMCKeyValue::compare(SMC_KEY, SMC_KEY): ascending ASCII order.
constexpr int smc_key_compare(uint32_t a, uint32_t b) {
    if (a == b) return 0;
    return smc_bswap32(a) < smc_bswap32(b) ? -1 : 1;
}

constexpr char smc_hex_digit(uint8_t idx) {
    return (idx < 10u) ? static_cast<char>('0' + idx)
                       : static_cast<char>('A' + (idx - 10u));
}

constexpr uint32_t smc_gpu_key(char p0, char p1, uint8_t gpu_idx, char p3) {
    return smc_make_key(p0, p1, smc_hex_digit(gpu_idx), p3);
}

constexpr uint32_t smc_fan_key(uint8_t fan_idx, char s0, char s1) {
    return smc_make_key('F', smc_hex_digit(fan_idx), s0, s1);
}

// Supported Garnet GPU PCI IDs for dynamic multi-GPU enumeration in SMCGarnetGPU
// (mirrors amdgpu_asic.cpp without linking Garnet.kext symbols).
constexpr bool smc_is_supported_gpu_pci(uint16_t vendor_id, uint16_t device_id) {
    return vendor_id == 0x1002u &&
           (device_id == 0x7550u || device_id == 0x7551u || device_id == 0x7590u);
}

enum class SmcKeyKind : uint8_t {
    TempEdge = 0,       // TGDD (legacy GPU 0 edge)
    TempProximity,      // TG{i}P / TG{i}p (GPU i proximity / edge)
    TempHotspot,        // TG{i}D / TG{i}d (GPU i die / hotspot)
    TempVram,           // TG{i}M (GPU i VRAM; plus TG1d on single-GPU MacPro7,1 compat)
    TempVr,             // TG{i}V (GPU i VR)
    PowerTbp,           // PG{i}R (GPU i rail / TBP)
    PowerCore,          // PG{i}C (GPU i core / socket)
    PowerTotalRail,     // PGTR   (aggregate rail power across all bound GPUs)
    VoltageCore,        // VG{i}C (GPU i core voltage, Volts)
    CurrentCore,        // IG{i}C (GPU i core current, Amps; only emitted when hardware-verified)
    FanNum,             // FNum   (total GPU fans = gpu_count)
    FanId,              // F{i}ID (per-GPU fan descriptor)
    FanActual,          // F{i}Ac (per-GPU fan actual RPM)
    FanMin,             // F{i}Mn (per-GPU fan min RPM)
    FanMax,             // F{i}Mx (per-GPU fan max RPM)
    FanSafe,            // F{i}Sf (per-GPU fan safe RPM)
    FanTarget,          // F{i}Tg (per-GPU fan target RPM, writable)
    FanMode,            // F{i}Md (per-GPU fan manual mode, writable)
    FanForceMask,       // FS!    (bit i = GPU i manual mode, writable)
};

enum class SmcWireType : uint8_t {
    Sp78 = 0,
    Flt,
    Fpe2,
    Uint8,
    Uint16,
    Fds,
};

struct SmcKeyDesc {
    uint32_t    key;
    SmcKeyKind  kind;
    SmcWireType wire_type;
    uint8_t     size;
    uint8_t     gpu_index;
    bool        writable;
    bool        is_const;
};

// Standard single-GPU key constants (for tests and callers).
constexpr uint32_t kKeyTGDD = smc_make_key('T', 'G', 'D', 'D');
constexpr uint32_t kKeyTG0D = smc_gpu_key('T', 'G', 0u, 'D');
constexpr uint32_t kKeyTG0d = smc_gpu_key('T', 'G', 0u, 'd');
constexpr uint32_t kKeyTG0P = smc_gpu_key('T', 'G', 0u, 'P');
constexpr uint32_t kKeyTG0p = smc_gpu_key('T', 'G', 0u, 'p');
constexpr uint32_t kKeyTG0M = smc_gpu_key('T', 'G', 0u, 'M');
constexpr uint32_t kKeyTG0V = smc_gpu_key('T', 'G', 0u, 'V');
constexpr uint32_t kKeyTG1d = smc_gpu_key('T', 'G', 1u, 'd');
constexpr uint32_t kKeyPG0R = smc_gpu_key('P', 'G', 0u, 'R');
constexpr uint32_t kKeyPG0C = smc_gpu_key('P', 'G', 0u, 'C');
constexpr uint32_t kKeyPGTR = smc_make_key('P', 'G', 'T', 'R');
constexpr uint32_t kKeyVG0C = smc_gpu_key('V', 'G', 0u, 'C');
constexpr uint32_t kKeyIG0C = smc_gpu_key('I', 'G', 0u, 'C');

constexpr uint32_t kKeyFNum = smc_make_key('F', 'N', 'u', 'm');
constexpr uint32_t kKeyF0Ac = smc_fan_key(0u, 'A', 'c');
constexpr uint32_t kKeyF0ID = smc_fan_key(0u, 'I', 'D');
constexpr uint32_t kKeyF0Md = smc_fan_key(0u, 'M', 'd');
constexpr uint32_t kKeyF0Mn = smc_fan_key(0u, 'M', 'n');
constexpr uint32_t kKeyF0Mx = smc_fan_key(0u, 'M', 'x');
constexpr uint32_t kKeyF0Sf = smc_fan_key(0u, 'S', 'f');
constexpr uint32_t kKeyF0Tg = smc_fan_key(0u, 'T', 'g');
constexpr uint32_t kKeyFS   = smc_make_key('F', 'S', '!', ' ');

// Upper bound on keys across kSmcMaxGpus:
// per GPU: up to 10 sensor keys (TG{i}D/d/P/p/M/V, PG{i}R/C, VG{i}C, IG{i}C) + 7 fan keys = 17
// global: TGDD, PGTR, FNum, FS!  = 4
// single-GPU compat: TG1d (GPU 0 VRAM temp for MacPro7,1 iStat Menus; owned by GPU 1 die when gpu_count > 1) = 1
constexpr size_t kSmcPerGpuSensorKeys    = 9u; // without optional IG{i}C
constexpr size_t kSmcPerGpuFanKeys       = 7u;
constexpr size_t kSmcGlobalSensorKeys    = 2u; // TGDD, PGTR
constexpr size_t kSmcSingleGpuCompatKeys = 1u; // TG1d (GPU 0 VRAM temp when gpu_count == 1)
constexpr size_t kSmcGlobalFanKeys       = 2u; // FNum, FS!
constexpr size_t kSmcDefaultKeyCount     = kSmcPerGpuSensorKeys + kSmcGlobalSensorKeys + kSmcSingleGpuCompatKeys; // 12 (single GPU)
constexpr size_t kSmcFanKeyCount         = kSmcPerGpuFanKeys + kSmcGlobalFanKeys;       // 9 (single GPU)
constexpr size_t kSmcMaxKeyCount         = static_cast<size_t>(kSmcMaxGpus) * (kSmcPerGpuSensorKeys + 1u + kSmcPerGpuFanKeys) +
                                           kSmcGlobalSensorKeys + kSmcGlobalFanKeys;    // 72
static_assert(kSmcMaxKeyCount >= kSmcDefaultKeyCount + 1u + kSmcFanKeyCount,
              "kSmcMaxKeyCount must hold single-GPU sensors, compat alias, current, and fans");

// Fan policy arbitration: VirtualSMC/Info.plist seeds FNum in core dataStorage and
// VirtualSMCKeystore::loadPlugin panics ("attempt to override twice") if a second
// plugin submits FNum alongside SMCSuperIO / SMCDellSensors / YogaSMC / AsusSMC.
enum class FanBootArg : uint8_t {
    Auto      = 0, // boot-arg omitted: enable automatically when no competing fan owner is loaded
    ForceOff  = 1, // garnet-smc-fans=0: explicitly disabled
    RequestOn = 2, // garnet-smc-fans=1: enable when safe (still defers if a competing FNum owner is loaded)
};

enum class FanModeResult : uint8_t {
    Enabled          = 0,
    DisabledByArg    = 1,
    DeferredConflict = 2,
};

constexpr FanModeResult smc_decide_fan_policy(FanBootArg arg, bool has_competing_fan_plugin) {
    if (arg == FanBootArg::ForceOff) return FanModeResult::DisabledByArg;
    if (has_competing_fan_plugin) return FanModeResult::DeferredConflict;
    return FanModeResult::Enabled;
}

constexpr const char *smc_fan_mode_name(FanModeResult r) {
    switch (r) {
    case FanModeResult::Enabled:          return "enabled";
    case FanModeResult::DisabledByArg:    return "disabled";
    case FanModeResult::DeferredConflict: return "deferred-conflict";
    }
    return "disabled";
}

constexpr uint8_t smc_clamp_gpu_count(uint32_t detected) {
    if (detected == 0u) return 1u;
    if (detected > kSmcMaxGpus) return kSmcMaxGpus;
    return static_cast<uint8_t>(detected);
}

// Collects keys for gpu_count GPUs (1..kSmcMaxGpus) and sorts strictly ascending
// by VirtualSMC key order.
inline size_t smc_collect_keys_multi(uint8_t gpu_count,
                                     bool enable_fans,
                                     bool include_current,
                                     SmcKeyDesc *out,
                                     size_t cap) {
    if (!out || cap == 0u) return 0u;
    const uint8_t n_gpus = smc_clamp_gpu_count(gpu_count);
    size_t n = 0u;
    auto push = [&](const SmcKeyDesc &d) {
        if (n < cap) out[n++] = d;
    };

    // Global / primary legacy keys.
    push({kKeyTGDD, SmcKeyKind::TempEdge,       SmcWireType::Sp78, 2u, 0u, false, false});
    push({kKeyPGTR, SmcKeyKind::PowerTotalRail, SmcWireType::Flt,  4u, 0u, false, false});

    // Per-GPU sensor keys (0 .. n_gpus-1).
    for (uint8_t g = 0u; g < n_gpus; ++g) {
        push({smc_gpu_key('T', 'G', g, 'D'), SmcKeyKind::TempHotspot,   SmcWireType::Sp78, 2u, g, false, false});
        push({smc_gpu_key('T', 'G', g, 'd'), SmcKeyKind::TempHotspot,   SmcWireType::Sp78, 2u, g, false, false});
        push({smc_gpu_key('T', 'G', g, 'P'), SmcKeyKind::TempProximity, SmcWireType::Sp78, 2u, g, false, false});
        push({smc_gpu_key('T', 'G', g, 'p'), SmcKeyKind::TempProximity, SmcWireType::Sp78, 2u, g, false, false});
        push({smc_gpu_key('T', 'G', g, 'M'), SmcKeyKind::TempVram,      SmcWireType::Sp78, 2u, g, false, false});
        push({smc_gpu_key('T', 'G', g, 'V'), SmcKeyKind::TempVr,        SmcWireType::Sp78, 2u, g, false, false});
        push({smc_gpu_key('P', 'G', g, 'R'), SmcKeyKind::PowerTbp,      SmcWireType::Flt,  4u, g, false, false});
        push({smc_gpu_key('P', 'G', g, 'C'), SmcKeyKind::PowerCore,     SmcWireType::Flt,  4u, g, false, false});
        push({smc_gpu_key('V', 'G', g, 'C'), SmcKeyKind::VoltageCore,   SmcWireType::Flt,  4u, g, false, false});
        if (include_current) {
            push({smc_gpu_key('I', 'G', g, 'C'), SmcKeyKind::CurrentCore, SmcWireType::Flt, 4u, g, false, false});
        }
    }

    // Single-GPU iStat Menus MacPro7,1 memory-temperature compatibility alias:
    // on multi-GPU systems TG1d belongs to GPU 1 die/hotspot above (zero collision).
    if (n_gpus == 1u) {
        push({kKeyTG1d, SmcKeyKind::TempVram, SmcWireType::Sp78, 2u, 0u, false, false});
    }

    if (enable_fans) {
        push({kKeyFNum, SmcKeyKind::FanNum,       SmcWireType::Uint8,  1u, 0u, false, true});
        push({kKeyFS,   SmcKeyKind::FanForceMask, SmcWireType::Uint16, 2u, 0u, true,  false});
        for (uint8_t g = 0u; g < n_gpus; ++g) {
            push({smc_fan_key(g, 'A', 'c'), SmcKeyKind::FanActual, SmcWireType::Fpe2,  2u,  g, false, false});
            push({smc_fan_key(g, 'I', 'D'), SmcKeyKind::FanId,     SmcWireType::Fds,   16u, g, false, true});
            push({smc_fan_key(g, 'M', 'd'), SmcKeyKind::FanMode,   SmcWireType::Uint8, 1u,  g, true,  false});
            push({smc_fan_key(g, 'M', 'n'), SmcKeyKind::FanMin,    SmcWireType::Fpe2,  2u,  g, false, false});
            push({smc_fan_key(g, 'M', 'x'), SmcKeyKind::FanMax,    SmcWireType::Fpe2,  2u,  g, false, false});
            push({smc_fan_key(g, 'S', 'f'), SmcKeyKind::FanSafe,   SmcWireType::Fpe2,  2u,  g, false, false});
            push({smc_fan_key(g, 'T', 'g'), SmcKeyKind::FanTarget, SmcWireType::Fpe2,  2u,  g, true,  false});
        }
    }

    for (size_t i = 1u; i < n; ++i) {
        SmcKeyDesc cur = out[i];
        size_t j = i;
        while (j > 0u && smc_key_compare(out[j - 1u].key, cur.key) > 0) {
            out[j] = out[j - 1u];
            --j;
        }
        out[j] = cur;
    }
    return n;
}

// Single-GPU convenience wrapper.
inline size_t smc_collect_keys(bool enable_fans, SmcKeyDesc *out, size_t cap) {
    return smc_collect_keys_multi(1u, enable_fans, false, out, cap);
}

// Apple SMC sp78: big-endian signed 16-bit Q7.8 fixed-point, clamped to [-128, 127] C.
inline void smc_encode_sp78(int32_t temp_c, uint8_t out[2]) {
    if (temp_c < -128) temp_c = -128;
    if (temp_c > 127) temp_c = 127;
    uint16_t raw = static_cast<uint16_t>(static_cast<int16_t>(temp_c * 256));
    out[0] = static_cast<uint8_t>((raw >> 8u) & 0xFFu);
    out[1] = static_cast<uint8_t>(raw & 0xFFu);
}

inline int16_t smc_decode_sp78_int(const uint8_t in[2]) {
    uint16_t raw = static_cast<uint16_t>((static_cast<uint16_t>(in[0]) << 8u) | in[1]);
    return static_cast<int16_t>(static_cast<int16_t>(raw) >> 8);
}

// IEEE-754 binary32 little-endian encoding of a non-negative integer using integer ops.
inline void smc_encode_flt_u32(uint32_t value, uint8_t out[4]) {
    uint32_t bits = 0u;
    if (value != 0u) {
        uint32_t msb = 31u - static_cast<uint32_t>(__builtin_clz(value));
        uint32_t exp = 127u + msb;
        uint32_t mant = 0u;
        if (msb <= 23u) {
            mant = (value << (23u - msb)) & 0x7FFFFFu;
        } else {
            uint32_t shift = msb - 23u;
            uint32_t half = 1u << (shift - 1u);
            uint32_t rem = value & ((1u << shift) - 1u);
            uint32_t q = value >> shift;
            if (rem > half || (rem == half && (q & 1u))) {
                ++q;
                if (q == (1u << 24u)) {
                    q >>= 1u;
                    ++exp;
                }
            }
            mant = q & 0x7FFFFFu;
        }
        bits = (exp << 23u) | mant;
    }
    out[0] = static_cast<uint8_t>(bits & 0xFFu);
    out[1] = static_cast<uint8_t>((bits >> 8u) & 0xFFu);
    out[2] = static_cast<uint8_t>((bits >> 16u) & 0xFFu);
    out[3] = static_cast<uint8_t>((bits >> 24u) & 0xFFu);
}

// Pure-integer IEEE-754 binary32 little-endian encoding of (milli / 1000.0),
// exact to 0.5 ULP (round-to-nearest-even) without x87/SSE or 128-bit helpers.
inline void smc_encode_flt_milli(uint32_t milli, uint8_t out[4]) {
    if (milli == 0u) {
        out[0] = out[1] = out[2] = out[3] = 0u;
        return;
    }
    if (milli > 1000000000u) {
        smc_encode_flt_u32(milli / 1000u, out);
        return;
    }
    uint64_t num = static_cast<uint64_t>(milli);
    uint64_t den = 1000ull;
    int32_t exp = 0;
    if (num >= den) {
        while ((den << 1u) <= num) {
            den <<= 1u;
            ++exp;
        }
    } else {
        while (num < den) {
            num <<= 1u;
            --exp;
        }
    }
    // Now 1 <= num/den < 2 and num < 2^31, so (num << 23) < 2^54 < 2^64.
    const uint64_t scaled = num << 23u;
    uint64_t q = scaled / den;
    const uint64_t rem = scaled % den;
    const uint64_t twice_rem = rem << 1u;
    if (twice_rem > den || (twice_rem == den && (q & 1ull))) {
        ++q;
        if (q == (1ull << 24u)) {
            q >>= 1u;
            ++exp;
        }
    }
    const uint32_t biased_exp = static_cast<uint32_t>(127 + exp);
    const uint32_t bits = (biased_exp << 23u) | static_cast<uint32_t>(q & 0x7FFFFFull);
    out[0] = static_cast<uint8_t>(bits & 0xFFu);
    out[1] = static_cast<uint8_t>((bits >> 8u) & 0xFFu);
    out[2] = static_cast<uint8_t>((bits >> 16u) & 0xFFu);
    out[3] = static_cast<uint8_t>((bits >> 24u) & 0xFFu);
}

// Apple SMC fpe2: big-endian unsigned 14.2 fixed-point RPM.
inline void smc_encode_fpe2(uint32_t rpm, uint8_t out[2]) {
    if (rpm > kMaxFpe2Rpm) rpm = kMaxFpe2Rpm;
    uint16_t raw = static_cast<uint16_t>(rpm << 2u);
    out[0] = static_cast<uint8_t>((raw >> 8u) & 0xFFu);
    out[1] = static_cast<uint8_t>(raw & 0xFFu);
}

inline uint16_t smc_decode_fpe2(const uint8_t in[2]) {
    uint16_t raw = static_cast<uint16_t>((static_cast<uint16_t>(in[0]) << 8u) | in[1]);
    return static_cast<uint16_t>(raw >> 2u);
}

inline void smc_encode_ui16_be(uint16_t v, uint8_t out[2]) {
    out[0] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    out[1] = static_cast<uint8_t>(v & 0xFFu);
}

inline uint16_t smc_decode_ui16_be(const uint8_t in[2]) {
    return static_cast<uint16_t>((static_cast<uint16_t>(in[0]) << 8u) | in[1]);
}

inline void smc_fill_fan_id(uint8_t gpu_index, uint8_t gpu_count, uint8_t out[16]) {
    memset(out, 0, 16u);
    if (gpu_count <= 1u) {
        static constexpr char kSingle[12] = {'G','P','U',' ','F','a','n',' ',' ',' ',' ',' '};
        memcpy(out + 4u, kSingle, sizeof(kSingle));
    } else {
        char label[12] = {'G','P','U',' ',smc_hex_digit(gpu_index),' ','F','a','n',' ',' ',' '};
        memcpy(out + 4u, label, sizeof(label));
    }
}

inline void smc_fill_f0id(uint8_t out[16]) {
    smc_fill_fan_id(0u, 1u, out);
}

inline uint32_t smc_select_power_watts(const GarnetTelemetryV2 &v2,
                                       const GarnetTelemetryV3 &v3) {
    if ((v2.valid_mask & GARNET_TELEM2_TOTAL_POWER) && v2.total_power_w > 0u) {
        return v2.total_power_w;
    }
    if (v3.valid_mask & GARNET_TELEM3_SOCKET_POWER) {
        return v3.socket_power_w;
    }
    return 0u;
}

inline uint32_t smc_rpm_to_pwm_pct(uint32_t rpm, uint32_t rpm_est_max) {
    if (rpm == 0u) return 0u;
    uint32_t max_rpm = (rpm_est_max > 0u) ? rpm_est_max : kDefaultMaxFanRpm;
    uint32_t pct = (rpm * 100u + (max_rpm / 2u)) / max_rpm;
    return (pct > 100u) ? 100u : pct;
}

inline uint32_t smc_pct_to_rpm(uint32_t pct, uint32_t rpm_est_max) {
    if (pct == 0u) return 0u;
    if (pct > 100u) pct = 100u;
    uint32_t max_rpm = (rpm_est_max > 0u) ? rpm_est_max : kDefaultMaxFanRpm;
    return (pct * max_rpm) / 100u;
}

// SMC plugin honours garnet=0; boot watchdog parking is checked separately.
inline bool smc_should_submit_plugin(bool garnet_disabled) {
    return !garnet_disabled;
}

// Lock-free binding between one SMCGarnetGPU slot and a GarnetDriver instance.
// Supports both GarnetSmcOpsV1 and GarnetSmcOpsV2 (prefix-compatible).
class GarnetSmcBinding {
public:
    bool bind(const GarnetSmcOpsV1 *candidate) {
        if (!candidate) return false;
        if (candidate->magic != GARNET_SMC_OPS_MAGIC) return false;
        if (candidate->version < GARNET_SMC_OPS_VERSION) return false;
        if (candidate->struct_size < sizeof(GarnetSmcOpsV1)) return false;
        if (!candidate->read_telemetry) return false;

        uint32_t idx = 0u;
        uint32_t bdf = 0u;
        bool has_v2 = false;
        if (candidate->version >= GARNET_SMC_OPS_VERSION_V2 &&
            candidate->struct_size >= sizeof(GarnetSmcOpsV2)) {
            const auto *v2 = reinterpret_cast<const GarnetSmcOpsV2 *>(candidate);
            if (v2->gpu_index >= kSmcMaxGpus) return false;
            idx = v2->gpu_index;
            bdf = v2->pci_bdf;
            has_v2 = true;
        }

        unbind();
        ops_ = *candidate;
        gpu_index_ = idx;
        pci_bdf_ = bdf;
        has_v2_ = has_v2;
        __atomic_fetch_add(&epoch_, 1u, __ATOMIC_ACQ_REL);
        __atomic_store_n(&active_, 1u, __ATOMIC_RELEASE);
        return true;
    }

    void unbind() {
        __atomic_store_n(&active_, 0u, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&epoch_, 1u, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&in_flight_, __ATOMIC_ACQUIRE) != 0u) {
            // Bounded by lock-free non-blocking seqlock readers.
        }
        memset(&ops_, 0, sizeof(ops_));
        gpu_index_ = 0u;
        pci_bdf_ = 0u;
        has_v2_ = false;
    }

    bool is_bound() const {
        return __atomic_load_n(&active_, __ATOMIC_ACQUIRE) != 0u;
    }

    uint64_t epoch() const {
        return __atomic_load_n(&epoch_, __ATOMIC_ACQUIRE);
    }

    bool has_v2_identity() const { return has_v2_; }
    uint32_t gpu_index() const { return gpu_index_; }
    uint32_t pci_bdf() const { return pci_bdf_; }

    bool read_telemetry(GarnetTelemetryV2 &v2, GarnetTelemetryV3 &v3) const {
        memset(&v2, 0, sizeof(v2));
        memset(&v3, 0, sizeof(v3));
        if (__atomic_load_n(&active_, __ATOMIC_ACQUIRE) == 0u) return false;
        __atomic_fetch_add(&in_flight_, 1u, __ATOMIC_SEQ_CST);
        bool ok = false;
        if (__atomic_load_n(&active_, __ATOMIC_ACQUIRE) != 0u && ops_.read_telemetry != nullptr) {
            ok = (ops_.read_telemetry(ops_.ctx, &v2, &v3) == 0);
        }
        __atomic_fetch_sub(&in_flight_, 1u, __ATOMIC_RELEASE);
        if (!ok) {
            memset(&v2, 0, sizeof(v2));
            memset(&v3, 0, sizeof(v3));
        }
        return ok;
    }

    bool read_fan(GarnetFanState &out) const {
        memset(&out, 0, sizeof(out));
        if (__atomic_load_n(&active_, __ATOMIC_ACQUIRE) == 0u) return false;
        __atomic_fetch_add(&in_flight_, 1u, __ATOMIC_SEQ_CST);
        bool ok = false;
        if (__atomic_load_n(&active_, __ATOMIC_ACQUIRE) != 0u && ops_.read_fan != nullptr) {
            ok = (ops_.read_fan(ops_.ctx, &out) == 0);
        }
        __atomic_fetch_sub(&in_flight_, 1u, __ATOMIC_RELEASE);
        if (!ok) {
            memset(&out, 0, sizeof(out));
        }
        return ok;
    }

    bool request_fan(uint32_t mode, uint32_t pct, uint32_t source) const {
        if (__atomic_load_n(&active_, __ATOMIC_ACQUIRE) == 0u) return false;
        __atomic_fetch_add(&in_flight_, 1u, __ATOMIC_SEQ_CST);
        bool ok = false;
        if (__atomic_load_n(&active_, __ATOMIC_ACQUIRE) != 0u && ops_.request_fan != nullptr) {
            ok = (ops_.request_fan(ops_.ctx, mode, pct, source) == 0);
        }
        __atomic_fetch_sub(&in_flight_, 1u, __ATOMIC_RELEASE);
        return ok;
    }

private:
    uint32_t         active_{0u};
    uint64_t         epoch_{0u};
    mutable uint32_t in_flight_{0u};
    GarnetSmcOpsV1   ops_{};
    uint32_t         gpu_index_{0u};
    uint32_t         pci_bdf_{0u};
    bool             has_v2_{false};
};

// Multi-GPU lock-free binding table (up to kSmcMaxGpus concurrent GarnetDriver instances).
// Readers access slots_[i] locklessly; bind/unbind are serialized by the caller or IOKit
// matching workloop and track an opaque driver tag pointer (never dereferenced or retained).
class GarnetSmcMultiBinding {
public:
    bool bind_driver(const GarnetSmcOpsV1 *ops, const void *driver_tag, uint32_t *out_slot = nullptr) {
        if (!ops || !driver_tag) return false;
        if (ops->magic != GARNET_SMC_OPS_MAGIC ||
            ops->version < GARNET_SMC_OPS_VERSION ||
            ops->struct_size < sizeof(GarnetSmcOpsV1) ||
            !ops->read_telemetry) {
            return false;
        }

        uint32_t target = kInvalidSlot;
        // Prefer explicit V2 gpu_index when supplied.
        if (ops->version >= GARNET_SMC_OPS_VERSION_V2 &&
            ops->struct_size >= sizeof(GarnetSmcOpsV2)) {
            const auto *v2 = reinterpret_cast<const GarnetSmcOpsV2 *>(ops);
            if (v2->gpu_index >= kSmcMaxGpus) return false;
            target = v2->gpu_index;
        } else {
            // V1 fallback: rebind existing slot for same driver_tag or pick first free slot.
            for (uint32_t i = 0u; i < kSmcMaxGpus; ++i) {
                if (tags_[i] == driver_tag) { target = i; break; }
            }
            if (target == kInvalidSlot) {
                for (uint32_t i = 0u; i < kSmcMaxGpus; ++i) {
                    if (tags_[i] == nullptr && !slots_[i].is_bound()) { target = i; break; }
                }
            }
        }
        if (target >= kSmcMaxGpus) return false;
        // Clear any stale binding for the same driver_tag at a different slot.
        for (uint32_t i = 0u; i < kSmcMaxGpus; ++i) {
            if (i != target && tags_[i] == driver_tag) {
                slots_[i].unbind();
                tags_[i] = nullptr;
            }
        }
        if (!slots_[target].bind(ops)) return false;
        tags_[target] = driver_tag;
        if (out_slot) *out_slot = target;
        return true;
    }

    bool unbind_driver(const void *driver_tag, uint32_t *out_slot = nullptr) {
        if (!driver_tag) return false;
        for (uint32_t i = 0u; i < kSmcMaxGpus; ++i) {
            if (tags_[i] == driver_tag) {
                slots_[i].unbind();
                tags_[i] = nullptr;
                if (out_slot) *out_slot = i;
                return true;
            }
        }
        return false;
    }

    void unbind_all() {
        for (uint32_t i = 0u; i < kSmcMaxGpus; ++i) {
            slots_[i].unbind();
            tags_[i] = nullptr;
        }
    }

    const GarnetSmcBinding &slot(uint32_t idx) const {
        return slots_[idx < kSmcMaxGpus ? idx : 0u];
    }

    uint32_t bound_mask() const {
        uint32_t mask = 0u;
        for (uint32_t i = 0u; i < kSmcMaxGpus; ++i) {
            if (slots_[i].is_bound()) mask |= (1u << i);
        }
        return mask;
    }

    uint32_t bound_count() const {
        uint32_t count = 0u;
        for (uint32_t i = 0u; i < kSmcMaxGpus; ++i) {
            if (slots_[i].is_bound()) ++count;
        }
        return count;
    }

private:
    GarnetSmcBinding slots_[kSmcMaxGpus]{};
    const void      *tags_[kSmcMaxGpus]{};
};

// Evaluates a single SMC read key into out[0..size-1] without taking locks,
// supporting both per-GPU keys (gpu_index 0..gpu_count-1) and aggregate keys (PGTR, FS! ).
inline void smc_eval_key_read_multi(const GarnetSmcMultiBinding &multi,
                                    uint8_t gpu_count,
                                    uint8_t gpu_index,
                                    SmcKeyKind kind,
                                    uint8_t *out,
                                    uint8_t size) {
    memset(out, 0, size);
    const uint8_t n_gpus = smc_clamp_gpu_count(gpu_count);

    if (kind == SmcKeyKind::FanNum) {
        if (size >= 1u) out[0] = n_gpus;
        return;
    }
    if (kind == SmcKeyKind::FanId) {
        if (size >= 16u) smc_fill_fan_id(gpu_index, n_gpus, out);
        return;
    }
    if (kind == SmcKeyKind::PowerTotalRail) {
        if (size < 4u) return;
        uint32_t sum_w = 0u;
        for (uint8_t g = 0u; g < n_gpus; ++g) {
            const GarnetSmcBinding &b = multi.slot(g);
            if (!b.is_bound()) continue;
            GarnetTelemetryV2 v2{};
            GarnetTelemetryV3 v3{};
            if (b.read_telemetry(v2, v3)) {
                sum_w += smc_select_power_watts(v2, v3);
            }
        }
        smc_encode_flt_u32(sum_w, out);
        return;
    }
    if (kind == SmcKeyKind::FanForceMask) {
        if (size < 2u) return;
        uint16_t mask = 0u;
        for (uint8_t g = 0u; g < n_gpus; ++g) {
            const GarnetSmcBinding &b = multi.slot(g);
            if (!b.is_bound()) continue;
            GarnetFanState fan{};
            if (b.read_fan(fan) && fan.valid && fan.mode != 0u) {
                mask |= static_cast<uint16_t>(1u << g);
            }
        }
        smc_encode_ui16_be(mask, out);
        return;
    }

    if (gpu_index >= kSmcMaxGpus) return;
    const GarnetSmcBinding &binding = multi.slot(gpu_index);
    if (!binding.is_bound()) return;

    switch (kind) {
    case SmcKeyKind::TempEdge:
    case SmcKeyKind::TempProximity:
    case SmcKeyKind::TempHotspot:
    case SmcKeyKind::TempVram:
    case SmcKeyKind::TempVr:
    case SmcKeyKind::PowerTbp:
    case SmcKeyKind::PowerCore:
    case SmcKeyKind::VoltageCore:
    case SmcKeyKind::CurrentCore:
    case SmcKeyKind::FanActual: {
        GarnetTelemetryV2 v2{};
        GarnetTelemetryV3 v3{};
        if (!binding.read_telemetry(v2, v3)) return;
        if ((kind == SmcKeyKind::TempEdge || kind == SmcKeyKind::TempProximity) &&
            (v2.valid_mask & GARNET_TELEM2_TEMP) && size >= 2u) {
            smc_encode_sp78(v2.temp_c, out);
        } else if (kind == SmcKeyKind::TempHotspot && (v3.valid_mask & GARNET_TELEM3_HOTSPOT_TEMP) && size >= 2u) {
            smc_encode_sp78(v3.hotspot_temp_c, out);
        } else if (kind == SmcKeyKind::TempVram && (v3.valid_mask & GARNET_TELEM3_VRAM_TEMP) && size >= 2u) {
            smc_encode_sp78(v3.vram_temp_c, out);
        } else if (kind == SmcKeyKind::TempVr && (v3.valid_mask & GARNET_TELEM3_VR_TEMP) && size >= 2u) {
            smc_encode_sp78(v3.vr_temp_c, out);
        } else if (kind == SmcKeyKind::PowerTbp && size >= 4u) {
            smc_encode_flt_u32(smc_select_power_watts(v2, v3), out);
        } else if (kind == SmcKeyKind::PowerCore && (v3.valid_mask & GARNET_TELEM3_SOCKET_POWER) && size >= 4u) {
            smc_encode_flt_u32(v3.socket_power_w, out);
        } else if (kind == SmcKeyKind::VoltageCore && (v3.valid_mask & GARNET_TELEM3_GFX_VOLTAGE) && size >= 4u) {
            smc_encode_flt_milli(v3.gfx_voltage_mv, out);
        } else if (kind == SmcKeyKind::CurrentCore && (v3.valid_mask & GARNET_TELEM3_GFX_CURRENT) && size >= 4u) {
            smc_encode_flt_milli(v3.gfx_current_ma, out);
        } else if (kind == SmcKeyKind::FanActual && (v2.valid_mask & GARNET_TELEM2_FAN_RPM) && size >= 2u) {
            smc_encode_fpe2(v2.fan_rpm, out);
        }
        return;
    }
    case SmcKeyKind::FanMin:
    case SmcKeyKind::FanMax:
    case SmcKeyKind::FanSafe:
    case SmcKeyKind::FanTarget:
    case SmcKeyKind::FanMode: {
        GarnetFanState fan{};
        if (!binding.read_fan(fan) || !fan.valid) return;
        uint32_t max_rpm = (fan.rpm_est_max > 0u) ? fan.rpm_est_max : kDefaultMaxFanRpm;
        if (kind == SmcKeyKind::FanMin && size >= 2u) {
            uint32_t min_rpm = smc_pct_to_rpm(fan.limit_min_pct, max_rpm);
            smc_encode_fpe2(min_rpm, out);
        } else if (kind == SmcKeyKind::FanMax && size >= 2u) {
            smc_encode_fpe2(max_rpm, out);
        } else if (kind == SmcKeyKind::FanSafe && size >= 2u) {
            uint32_t safe_rpm = (fan.rpm_est_max > 0u) ? (fan.rpm_est_max / 2u) : kDefaultSafeFanRpm;
            smc_encode_fpe2(safe_rpm, out);
        } else if (kind == SmcKeyKind::FanTarget && size >= 2u) {
            uint32_t target_rpm = 0u;
            if (fan.mode != 0u) {
                target_rpm = smc_pct_to_rpm(fan.user_pct, max_rpm);
            } else {
                GarnetTelemetryV2 v2{};
                GarnetTelemetryV3 v3{};
                if (binding.read_telemetry(v2, v3) && (v2.valid_mask & GARNET_TELEM2_FAN_RPM)) {
                    target_rpm = v2.fan_rpm;
                }
            }
            smc_encode_fpe2(target_rpm, out);
        } else if (kind == SmcKeyKind::FanMode && size >= 1u) {
            out[0] = (fan.mode != 0u) ? 1u : 0u;
        }
        return;
    }
    case SmcKeyKind::PowerTotalRail:
    case SmcKeyKind::FanForceMask:
    case SmcKeyKind::FanNum:
    case SmcKeyKind::FanId:
        return;
    }
}

// Single-GPU convenience evaluator for unit tests.
inline void smc_eval_key_read(const GarnetSmcBinding &binding,
                              SmcKeyKind kind,
                              uint8_t *out,
                              uint8_t size) {
    memset(out, 0, size);
    if (kind == SmcKeyKind::FanNum) {
        if (size >= 1u) out[0] = 1u;
        return;
    }
    if (kind == SmcKeyKind::FanId) {
        if (size >= 16u) smc_fill_f0id(out);
        return;
    }
    if (!binding.is_bound()) return;

    if (kind == SmcKeyKind::PowerTotalRail) {
        GarnetTelemetryV2 v2{};
        GarnetTelemetryV3 v3{};
        if (size >= 4u && binding.read_telemetry(v2, v3)) {
            smc_encode_flt_u32(smc_select_power_watts(v2, v3), out);
        }
        return;
    }
    if (kind == SmcKeyKind::FanForceMask) {
        GarnetFanState fan{};
        if (size >= 2u && binding.read_fan(fan) && fan.valid) {
            smc_encode_ui16_be((fan.mode != 0u) ? 1u : 0u, out);
        }
        return;
    }

    switch (kind) {
    case SmcKeyKind::TempEdge:
    case SmcKeyKind::TempProximity:
    case SmcKeyKind::TempHotspot:
    case SmcKeyKind::TempVram:
    case SmcKeyKind::TempVr:
    case SmcKeyKind::PowerTbp:
    case SmcKeyKind::PowerCore:
    case SmcKeyKind::VoltageCore:
    case SmcKeyKind::CurrentCore:
    case SmcKeyKind::FanActual: {
        GarnetTelemetryV2 v2{};
        GarnetTelemetryV3 v3{};
        if (!binding.read_telemetry(v2, v3)) return;
        if ((kind == SmcKeyKind::TempEdge || kind == SmcKeyKind::TempProximity) &&
            (v2.valid_mask & GARNET_TELEM2_TEMP) && size >= 2u) {
            smc_encode_sp78(v2.temp_c, out);
        } else if (kind == SmcKeyKind::TempHotspot && (v3.valid_mask & GARNET_TELEM3_HOTSPOT_TEMP) && size >= 2u) {
            smc_encode_sp78(v3.hotspot_temp_c, out);
        } else if (kind == SmcKeyKind::TempVram && (v3.valid_mask & GARNET_TELEM3_VRAM_TEMP) && size >= 2u) {
            smc_encode_sp78(v3.vram_temp_c, out);
        } else if (kind == SmcKeyKind::TempVr && (v3.valid_mask & GARNET_TELEM3_VR_TEMP) && size >= 2u) {
            smc_encode_sp78(v3.vr_temp_c, out);
        } else if (kind == SmcKeyKind::PowerTbp && size >= 4u) {
            smc_encode_flt_u32(smc_select_power_watts(v2, v3), out);
        } else if (kind == SmcKeyKind::PowerCore && (v3.valid_mask & GARNET_TELEM3_SOCKET_POWER) && size >= 4u) {
            smc_encode_flt_u32(v3.socket_power_w, out);
        } else if (kind == SmcKeyKind::VoltageCore && (v3.valid_mask & GARNET_TELEM3_GFX_VOLTAGE) && size >= 4u) {
            smc_encode_flt_milli(v3.gfx_voltage_mv, out);
        } else if (kind == SmcKeyKind::CurrentCore && (v3.valid_mask & GARNET_TELEM3_GFX_CURRENT) && size >= 4u) {
            smc_encode_flt_milli(v3.gfx_current_ma, out);
        } else if (kind == SmcKeyKind::FanActual && (v2.valid_mask & GARNET_TELEM2_FAN_RPM) && size >= 2u) {
            smc_encode_fpe2(v2.fan_rpm, out);
        }
        return;
    }
    case SmcKeyKind::FanMin:
    case SmcKeyKind::FanMax:
    case SmcKeyKind::FanSafe:
    case SmcKeyKind::FanTarget:
    case SmcKeyKind::FanMode: {
        GarnetFanState fan{};
        if (!binding.read_fan(fan) || !fan.valid) return;
        uint32_t max_rpm = (fan.rpm_est_max > 0u) ? fan.rpm_est_max : kDefaultMaxFanRpm;
        if (kind == SmcKeyKind::FanMin && size >= 2u) {
            uint32_t min_rpm = smc_pct_to_rpm(fan.limit_min_pct, max_rpm);
            smc_encode_fpe2(min_rpm, out);
        } else if (kind == SmcKeyKind::FanMax && size >= 2u) {
            smc_encode_fpe2(max_rpm, out);
        } else if (kind == SmcKeyKind::FanSafe && size >= 2u) {
            uint32_t safe_rpm = (fan.rpm_est_max > 0u) ? (fan.rpm_est_max / 2u) : kDefaultSafeFanRpm;
            smc_encode_fpe2(safe_rpm, out);
        } else if (kind == SmcKeyKind::FanTarget && size >= 2u) {
            uint32_t target_rpm = 0u;
            if (fan.mode != 0u) {
                target_rpm = smc_pct_to_rpm(fan.user_pct, max_rpm);
            } else {
                GarnetTelemetryV2 v2{};
                GarnetTelemetryV3 v3{};
                if (binding.read_telemetry(v2, v3) && (v2.valid_mask & GARNET_TELEM2_FAN_RPM)) {
                    target_rpm = v2.fan_rpm;
                }
            }
            smc_encode_fpe2(target_rpm, out);
        } else if (kind == SmcKeyKind::FanMode && size >= 1u) {
            out[0] = (fan.mode != 0u) ? 1u : 0u;
        }
        return;
    }
    case SmcKeyKind::PowerTotalRail:
    case SmcKeyKind::FanForceMask:
    case SmcKeyKind::FanNum:
    case SmcKeyKind::FanId:
        return;
    }
}

// Atomic staging for fan SMC writes coalesced over a 100 ms debounce window.
class GarnetSmcFanDebounce {
public:
    void stage_mode(uint8_t manual, uint64_t now_ns) {
        __atomic_store_n(&pending_mode_, manual ? 1u : 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&deadline_ns_, now_ns + kFanWriteDebounceNs, __ATOMIC_RELAXED);
        __atomic_store_n(&dirty_, 1u, __ATOMIC_RELEASE);
    }

    void stage_force_mask_for_gpu(uint16_t mask, uint8_t gpu_index, uint64_t now_ns) {
        if (gpu_index >= 16u) return;
        stage_mode(((mask >> gpu_index) & 1u) ? 1u : 0u, now_ns);
    }

    void stage_force_mask(uint16_t mask, uint64_t now_ns) {
        stage_force_mask_for_gpu(mask, 0u, now_ns);
    }

    void stage_target_rpm(uint16_t rpm, uint64_t now_ns) {
        __atomic_store_n(&pending_rpm_, static_cast<uint32_t>(rpm), __ATOMIC_RELAXED);
        __atomic_store_n(&has_rpm_, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&pending_mode_, rpm > 0u ? 1u : 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&deadline_ns_, now_ns + kFanWriteDebounceNs, __ATOMIC_RELAXED);
        __atomic_store_n(&dirty_, 1u, __ATOMIC_RELEASE);
    }

    bool has_pending() const {
        return __atomic_load_n(&dirty_, __ATOMIC_ACQUIRE) != 0u;
    }

    uint64_t deadline_ns() const {
        return __atomic_load_n(&deadline_ns_, __ATOMIC_ACQUIRE);
    }

    // Flushes staged write when now_ns >= deadline_ns (or force is true from timer).
    bool flush(const GarnetSmcBinding &binding, uint64_t now_ns, bool force = false) {
        if (__atomic_load_n(&dirty_, __ATOMIC_ACQUIRE) == 0u) return false;
        if (!force && now_ns < __atomic_load_n(&deadline_ns_, __ATOMIC_ACQUIRE)) return false;
        if (__atomic_exchange_n(&dirty_, 0u, __ATOMIC_ACQ_REL) == 0u) return false;

        uint32_t mode = __atomic_load_n(&pending_mode_, __ATOMIC_RELAXED);
        uint32_t pct = 0u;
        if (mode != 0u) {
            uint32_t rpm_est_max = 0u;
            GarnetFanState fan{};
            if (binding.read_fan(fan) && fan.valid) {
                rpm_est_max = fan.rpm_est_max;
                if (__atomic_load_n(&has_rpm_, __ATOMIC_RELAXED) == 0u) {
                    pct = fan.user_pct;
                }
            }
            if (__atomic_load_n(&has_rpm_, __ATOMIC_RELAXED) != 0u) {
                pct = smc_rpm_to_pwm_pct(__atomic_load_n(&pending_rpm_, __ATOMIC_RELAXED), rpm_est_max);
            }
            if (pct == 0u) {
                mode = 0u;
            }
        }
        return binding.request_fan(mode, pct, GARNET_FAN_SRC_SMC);
    }

private:
    uint32_t pending_mode_{0u};
    uint32_t pending_rpm_{0u};
    uint32_t has_rpm_{0u};
    uint32_t dirty_{0u};
    uint64_t deadline_ns_{0u};
};

} // namespace garnet_smc

#endif // GARNET_SMC_KEYS_PURE_H
