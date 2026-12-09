// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// Pure SMC key definitions, wire encoders, lock-free GarnetSmcOps binding,
// and 100 ms fan write debouncing shared by SMCGarnetGPU.kext and host tests.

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

constexpr uint64_t kFanWriteDebounceNs = 100ull * 1000ull * 1000ull; // 100 ms
constexpr uint32_t kDefaultMaxFanRpm   = 3000u;
constexpr uint32_t kDefaultSafeFanRpm  = 1200u;
constexpr uint32_t kMaxFpe2Rpm         = 16383u;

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

enum class SmcKeyKind : uint8_t {
    TempEdge = 0,
    TempHotspot,
    TempVram,
    TempVr,
    PowerTbp,
    FanNum,
    FanId,
    FanActual,
    FanMin,
    FanMax,
    FanSafe,
    FanTarget,
    FanMode,
    FanForceMask,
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
    bool        writable;
    bool        is_const;
};

constexpr uint32_t kKeyTGDD = smc_make_key('T', 'G', 'D', 'D');
constexpr uint32_t kKeyTG0D = smc_make_key('T', 'G', '0', 'D');
constexpr uint32_t kKeyTG0M = smc_make_key('T', 'G', '0', 'M');
constexpr uint32_t kKeyTG0V = smc_make_key('T', 'G', '0', 'V');
constexpr uint32_t kKeyPG0R = smc_make_key('P', 'G', '0', 'R');

constexpr uint32_t kKeyFNum = smc_make_key('F', 'N', 'u', 'm');
constexpr uint32_t kKeyF0Ac = smc_make_key('F', '0', 'A', 'c');
constexpr uint32_t kKeyF0ID = smc_make_key('F', '0', 'I', 'D');
constexpr uint32_t kKeyF0Md = smc_make_key('F', '0', 'M', 'd');
constexpr uint32_t kKeyF0Mn = smc_make_key('F', '0', 'M', 'n');
constexpr uint32_t kKeyF0Mx = smc_make_key('F', '0', 'M', 'x');
constexpr uint32_t kKeyF0Sf = smc_make_key('F', '0', 'S', 'f');
constexpr uint32_t kKeyF0Tg = smc_make_key('F', '0', 'T', 'g');
constexpr uint32_t kKeyFS   = smc_make_key('F', 'S', '!', ' ');

inline constexpr SmcKeyDesc kSmcDefaultKeys[] = {
    {kKeyPG0R, SmcKeyKind::PowerTbp,    SmcWireType::Flt,  4u, false, false},
    {kKeyTG0D, SmcKeyKind::TempHotspot, SmcWireType::Sp78, 2u, false, false},
    {kKeyTG0M, SmcKeyKind::TempVram,    SmcWireType::Sp78, 2u, false, false},
    {kKeyTG0V, SmcKeyKind::TempVr,      SmcWireType::Sp78, 2u, false, false},
    {kKeyTGDD, SmcKeyKind::TempEdge,    SmcWireType::Sp78, 2u, false, false},
};

inline constexpr SmcKeyDesc kSmcFanKeys[] = {
    {kKeyF0Ac, SmcKeyKind::FanActual,    SmcWireType::Fpe2,   2u,  false, false},
    {kKeyF0ID, SmcKeyKind::FanId,        SmcWireType::Fds,    16u, false, true},
    {kKeyF0Md, SmcKeyKind::FanMode,      SmcWireType::Uint8,  1u,  true,  false},
    {kKeyF0Mn, SmcKeyKind::FanMin,       SmcWireType::Fpe2,   2u,  false, false},
    {kKeyF0Mx, SmcKeyKind::FanMax,       SmcWireType::Fpe2,   2u,  false, false},
    {kKeyF0Sf, SmcKeyKind::FanSafe,      SmcWireType::Fpe2,   2u,  false, false},
    {kKeyF0Tg, SmcKeyKind::FanTarget,    SmcWireType::Fpe2,   2u,  true,  false},
    {kKeyFNum, SmcKeyKind::FanNum,       SmcWireType::Uint8,  1u,  false, true},
    {kKeyFS,   SmcKeyKind::FanForceMask, SmcWireType::Uint16, 2u,  true,  false},
};

constexpr size_t kSmcDefaultKeyCount = sizeof(kSmcDefaultKeys) / sizeof(kSmcDefaultKeys[0]);
constexpr size_t kSmcFanKeyCount     = sizeof(kSmcFanKeys) / sizeof(kSmcFanKeys[0]);
constexpr size_t kSmcMaxKeyCount     = kSmcDefaultKeyCount + kSmcFanKeyCount;

// Collects keys for the requested mode and sorts ascending by VirtualSMC order.
inline size_t smc_collect_keys(bool enable_fans, SmcKeyDesc *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; i < kSmcDefaultKeyCount && n < cap; ++i) {
        out[n++] = kSmcDefaultKeys[i];
    }
    if (enable_fans) {
        for (size_t i = 0; i < kSmcFanKeyCount && n < cap; ++i) {
            out[n++] = kSmcFanKeys[i];
        }
    }
    for (size_t i = 1; i < n; ++i) {
        SmcKeyDesc cur = out[i];
        size_t j = i;
        while (j > 0 && smc_key_compare(out[j - 1].key, cur.key) > 0) {
            out[j] = out[j - 1];
            --j;
        }
        out[j] = cur;
    }
    return n;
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

inline void smc_fill_f0id(uint8_t out[16]) {
    memset(out, 0, 16u);
    static constexpr char kLabel[12] = {'G','P','U',' ','F','a','n',' ',' ',' ',' ',' '};
    memcpy(out + 4u, kLabel, sizeof(kLabel));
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

// SMC plugin only honours garnet=0; it never reads the boot watchdog state.
inline bool smc_should_submit_plugin(bool garnet_disabled) {
    return !garnet_disabled;
}

// Lock-free binding between SMCGarnetGPU and GarnetDriver::GarnetSmcOpsV1.
// VirtualSMC callbacks execute under IOSimpleLock, so reads must never sleep
// or take an IOLock; unbind drains in-flight readers before clearing ops.
class GarnetSmcBinding {
public:
    bool bind(const GarnetSmcOpsV1 *candidate) {
        if (!candidate) return false;
        if (candidate->magic != GARNET_SMC_OPS_MAGIC) return false;
        if (candidate->version < GARNET_SMC_OPS_VERSION) return false;
        if (candidate->struct_size < sizeof(GarnetSmcOpsV1)) return false;
        if (!candidate->read_telemetry) return false;

        unbind();
        ops_ = *candidate;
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
    }

    bool is_bound() const {
        return __atomic_load_n(&active_, __ATOMIC_ACQUIRE) != 0u;
    }

    uint64_t epoch() const {
        return __atomic_load_n(&epoch_, __ATOMIC_ACQUIRE);
    }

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
};

// Evaluates a single SMC read key into out[0..size-1] without taking locks.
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

    if (!binding.is_bound()) {
        return;
    }

    switch (kind) {
    case SmcKeyKind::TempEdge:
    case SmcKeyKind::TempHotspot:
    case SmcKeyKind::TempVram:
    case SmcKeyKind::TempVr:
    case SmcKeyKind::PowerTbp:
    case SmcKeyKind::FanActual: {
        GarnetTelemetryV2 v2{};
        GarnetTelemetryV3 v3{};
        if (!binding.read_telemetry(v2, v3)) return;
        if (kind == SmcKeyKind::TempEdge && (v2.valid_mask & GARNET_TELEM2_TEMP)) {
            smc_encode_sp78(v2.temp_c, out);
        } else if (kind == SmcKeyKind::TempHotspot && (v3.valid_mask & GARNET_TELEM3_HOTSPOT_TEMP)) {
            smc_encode_sp78(v3.hotspot_temp_c, out);
        } else if (kind == SmcKeyKind::TempVram && (v3.valid_mask & GARNET_TELEM3_VRAM_TEMP)) {
            smc_encode_sp78(v3.vram_temp_c, out);
        } else if (kind == SmcKeyKind::TempVr && (v3.valid_mask & GARNET_TELEM3_VR_TEMP)) {
            smc_encode_sp78(v3.vr_temp_c, out);
        } else if (kind == SmcKeyKind::PowerTbp) {
            smc_encode_flt_u32(smc_select_power_watts(v2, v3), out);
        } else if (kind == SmcKeyKind::FanActual && (v2.valid_mask & GARNET_TELEM2_FAN_RPM)) {
            smc_encode_fpe2(v2.fan_rpm, out);
        }
        return;
    }
    case SmcKeyKind::FanMin:
    case SmcKeyKind::FanMax:
    case SmcKeyKind::FanSafe:
    case SmcKeyKind::FanTarget:
    case SmcKeyKind::FanMode:
    case SmcKeyKind::FanForceMask: {
        GarnetFanState fan{};
        if (!binding.read_fan(fan) || !fan.valid) return;
        uint32_t max_rpm = (fan.rpm_est_max > 0u) ? fan.rpm_est_max : kDefaultMaxFanRpm;
        if (kind == SmcKeyKind::FanMin) {
            uint32_t min_rpm = smc_pct_to_rpm(fan.limit_min_pct, max_rpm);
            smc_encode_fpe2(min_rpm, out);
        } else if (kind == SmcKeyKind::FanMax) {
            smc_encode_fpe2(max_rpm, out);
        } else if (kind == SmcKeyKind::FanSafe) {
            uint32_t safe_rpm = (fan.rpm_est_max > 0u) ? (fan.rpm_est_max / 2u) : kDefaultSafeFanRpm;
            smc_encode_fpe2(safe_rpm, out);
        } else if (kind == SmcKeyKind::FanTarget) {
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
        } else if (kind == SmcKeyKind::FanMode) {
            out[0] = (fan.mode != 0u) ? 1u : 0u;
        } else if (kind == SmcKeyKind::FanForceMask) {
            smc_encode_ui16_be((fan.mode != 0u) ? 1u : 0u, out);
        }
        return;
    }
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

    void stage_force_mask(uint16_t mask, uint64_t now_ns) {
        stage_mode((mask & 1u) ? 1u : 0u, now_ns);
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
