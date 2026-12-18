// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_trace_ring_pure.h: Lock-free 4 MiB GPU submission timeline ring buffer
// (64 B/record) calibrated against always-on SMUIO Golden TSC (100 MHz) and
// host monotonic nanoseconds, plus minimal Perfetto TracePacket protobuf writer.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../GarnetNativeABI.h"

namespace amdgpu::trace_ring {

// Internal flags on RDNA4N_TRACE_EV_* records (backward-compatible bitmask in flags).
constexpr uint32_t kTraceFlagGfxGl2Inv      = 1u << 0;
constexpr uint32_t kTraceFlagGfxKernClear   = 1u << 1;
constexpr uint32_t kTraceFlagRetireTimeout  = 1u << 2;
constexpr uint32_t kTraceFlagVblSwFallback  = 1u << 3;
constexpr uint32_t kTraceFlagVblLate        = 1u << 4;
constexpr uint32_t kTraceFlagFlipZeroCopy   = 1u << 5;
constexpr uint32_t kTraceFlagFlipCopied     = 1u << 6;
constexpr uint32_t kTraceFlagFlipHeldBusy   = 1u << 7;
constexpr uint32_t kTraceFlagFlipPageon     = 1u << 8;
constexpr uint32_t kTraceFlagFlipDcc        = 1u << 9;
constexpr uint32_t kTraceFlagSubmitWs       = 1u << 10;

constexpr uint32_t trace_pid_of(int32_t ownerPid) {
    return (ownerPid > 0) ? static_cast<uint32_t>(ownerPid) : 0u;
}

// Cache-line isolated Vyukov bounded MPSC slot (seq published with release after rec write).
struct alignas(64) RingSlot {
    uint64_t            seq { 0ull };
    rdna4n_trace_record rec {};
};
static_assert(sizeof(RingSlot) == 128u, "RingSlot must be 128 B");

constexpr uint32_t kRingBytes   = 4u * 1024u * 1024u;
constexpr uint32_t kRingEntries = kRingBytes / sizeof(RingSlot); // 32768
constexpr uint32_t kRingMask    = kRingEntries - 1u;

static_assert((kRingEntries & (kRingEntries - 1u)) == 0u, "kRingEntries must be power of 2");

struct DualClockAnchor {
    uint64_t gpuTscTicks { 0ull };
    uint64_t hostAbsNs   { 0ull };
    uint64_t tscHz       { RDNA4N_TRACE_TSC_HZ };
};

// Pure 64-bit tick-to-nanosecond conversion (avoids ___udivti3 in kernel TUs).
inline uint64_t scale_ticks_to_ns_u64(uint64_t deltaTicks, uint64_t tscHz) {
    if (tscHz == 0ull) return 0ull;
    if (tscHz == RDNA4N_TRACE_TSC_HZ) {
        constexpr uint64_t kMax100MhzTicks = UINT64_MAX / 10ull;
        return (deltaTicks <= kMax100MhzTicks) ? (deltaTicks * 10ull) : UINT64_MAX;
    }
    constexpr uint64_t kNsPerSec = 1000000000ull;
    constexpr uint64_t kMulLimit = UINT64_MAX / kNsPerSec;
    const uint64_t wholeSec = deltaTicks / tscHz;
    if (wholeSec > kMulLimit) return UINT64_MAX;
    const uint64_t wholeNs = wholeSec * kNsPerSec;
    uint64_t rem = deltaTicks % tscHz;
    uint64_t hz = tscHz;
    while (rem > kMulLimit && hz > 1ull) {
        rem >>= 1u;
        hz >>= 1u;
    }
    const uint64_t fracNs = (hz > 0ull) ? ((rem * kNsPerSec) / hz) : 0ull;
    return (wholeNs <= UINT64_MAX - fracNs) ? (wholeNs + fracNs) : UINT64_MAX;
}

// Convert a SMUIO Golden TSC tick sample to calibrated host nanoseconds.
inline uint64_t gpu_tsc_to_host_ns(const DualClockAnchor &a, uint64_t gpuTicks) {
    if (a.tscHz == 0ull || gpuTicks == 0ull) return a.hostAbsNs;
    if (gpuTicks >= a.gpuTscTicks) {
        const uint64_t deltaNs = scale_ticks_to_ns_u64(gpuTicks - a.gpuTscTicks, a.tscHz);
        return (a.hostAbsNs <= UINT64_MAX - deltaNs) ? (a.hostAbsNs + deltaNs) : UINT64_MAX;
    }
    const uint64_t deltaNs = scale_ticks_to_ns_u64(a.gpuTscTicks - gpuTicks, a.tscHz);
    return (a.hostAbsNs > deltaNs) ? (a.hostAbsNs - deltaNs) : 0ull;
}

// Bounded MPSC lock-free ring buffer (Vyukov per-slot sequence) backed by caller-owned storage.
struct RingState {
    RingSlot       *slots    { nullptr };
    uint32_t        capacity { 0u };
    uint32_t        mask     { 0u };
    uint64_t        writeIdx { 0ull };
    uint64_t        readIdx  { 0ull };
    uint64_t        dropped  { 0ull };
    DualClockAnchor anchor   {};

    void attach(RingSlot *buf, uint32_t entries, const DualClockAnchor &anc) {
        if (!buf || entries == 0u || (entries & (entries - 1u)) != 0u) {
            detach();
            return;
        }
        for (uint32_t i = 0u; i < entries; ++i) {
            buf[i].rec = rdna4n_trace_record {};
            __atomic_store_n(&buf[i].seq, static_cast<uint64_t>(i), __ATOMIC_RELAXED);
        }
        slots    = buf;
        capacity = entries;
        mask     = entries - 1u;
        anchor   = anc;
        __atomic_store_n(&writeIdx, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&readIdx, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&dropped, 0ull, __ATOMIC_RELEASE);
    }

    void detach() {
        slots    = nullptr;
        capacity = 0u;
        mask     = 0u;
    }

    bool push(const rdna4n_trace_record &rec) {
        if (!slots || capacity == 0u) return false;
        uint64_t pos = __atomic_load_n(&writeIdx, __ATOMIC_RELAXED);
        for (;;) {
            RingSlot &slot = slots[static_cast<uint32_t>(pos) & mask];
            const uint64_t seq = __atomic_load_n(&slot.seq, __ATOMIC_ACQUIRE);
            const int64_t diff = static_cast<int64_t>(seq - pos);
            if (diff == 0) {
                if (__atomic_compare_exchange_n(&writeIdx, &pos, pos + 1ull, true,
                                                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                    slot.rec = rec;
                    __atomic_store_n(&slot.seq, pos + 1ull, __ATOMIC_RELEASE);
                    return true;
                }
            } else if (diff < 0) {
                __atomic_fetch_add(&dropped, 1ull, __ATOMIC_RELAXED);
                return false;
            } else {
                pos = __atomic_load_n(&writeIdx, __ATOMIC_RELAXED);
            }
        }
    }

    uint32_t pop_batch(rdna4n_trace_record *out, uint32_t maxCount) {
        if (!slots || !out || maxCount == 0u || capacity == 0u) return 0u;
        uint64_t r = __atomic_load_n(&readIdx, __ATOMIC_RELAXED);
        uint32_t popped = 0u;
        while (popped < maxCount) {
            RingSlot &slot = slots[static_cast<uint32_t>(r) & mask];
            const uint64_t seq = __atomic_load_n(&slot.seq, __ATOMIC_ACQUIRE);
            const int64_t diff = static_cast<int64_t>(seq - (r + 1ull));
            if (diff < 0) break;
            out[popped++] = slot.rec;
            __atomic_store_n(&slot.seq, r + static_cast<uint64_t>(capacity), __ATOMIC_RELEASE);
            ++r;
        }
        if (popped > 0u) {
            __atomic_store_n(&readIdx, r, __ATOMIC_RELEASE);
        }
        return popped;
    }

    uint64_t dropped_count() const {
        return __atomic_load_n(&dropped, __ATOMIC_RELAXED);
    }
};

// Minimal Perfetto TracePacket / TrackEvent protobuf wire encoder (host-testable).
inline size_t pb_write_varint(uint8_t *buf, size_t cap, size_t pos, uint64_t v) {
    while (v >= 0x80ull) {
        if (pos >= cap) return cap + 1u;
        buf[pos++] = static_cast<uint8_t>((v & 0x7Full) | 0x80ull);
        v >>= 7u;
    }
    if (pos >= cap) return cap + 1u;
    buf[pos++] = static_cast<uint8_t>(v);
    return pos;
}

inline size_t pb_write_tag(uint8_t *buf, size_t cap, size_t pos, uint32_t field, uint32_t wire) {
    return pb_write_varint(buf, cap, pos, (static_cast<uint64_t>(field) << 3u) | (wire & 7u));
}

inline size_t pb_write_bytes_field(uint8_t *buf, size_t cap, size_t pos, uint32_t field,
                                   const void *data, size_t len) {
    pos = pb_write_tag(buf, cap, pos, field, 2u);
    pos = pb_write_varint(buf, cap, pos, static_cast<uint64_t>(len));
    if (pos > cap || len > cap - pos) return cap + 1u;
    if (len > 0u) memcpy(buf + pos, data, len);
    return pos + len;
}

// Encodes one rdna4n_trace_record into a Perfetto Trace.packet (field 1, length-delimited)
// containing TracePacket.timestamp (field 8), TracePacket.track_event (field 11),
// and TracePacket.trusted_packet_sequence_id (field 10).
inline size_t encode_perfetto_record(const DualClockAnchor &anchor,
                                     const rdna4n_trace_record &rec,
                                     bool hadDrops,
                                     uint8_t *out,
                                     size_t outCap) {
    uint8_t evBuf[64];
    size_t evPos = 0u;
    // TrackEvent.type (field 9, varint: 3 = TYPE_INSTANT)
    evPos = pb_write_tag(evBuf, sizeof(evBuf), evPos, 9u, 0u);
    evPos = pb_write_varint(evBuf, sizeof(evBuf), evPos, 3ull);
    // TrackEvent.track_uuid (field 11, varint: engine_id + 1)
    evPos = pb_write_tag(evBuf, sizeof(evBuf), evPos, 11u, 0u);
    evPos = pb_write_varint(evBuf, sizeof(evBuf), evPos,
                            (static_cast<uint64_t>(rec.event_type) << 16u) | rec.engine_id | 1ull);
    // TrackEvent.name (field 23, string)
    const char *name = "gpu_event";
    switch (rec.event_type) {
    case RDNA4N_TRACE_EV_GFX_SUBMIT:  name = "gfx_submit"; break;
    case RDNA4N_TRACE_EV_GFX_RETIRE:  name = "gfx_retire"; break;
    case RDNA4N_TRACE_EV_KCQ_SUBMIT:  name = "kcq_submit"; break;
    case RDNA4N_TRACE_EV_KCQ_RETIRE:  name = "kcq_retire"; break;
    case RDNA4N_TRACE_EV_SDMA_SUBMIT: name = "sdma_submit"; break;
    case RDNA4N_TRACE_EV_SDMA_RETIRE: name = "sdma_retire"; break;
    case RDNA4N_TRACE_EV_VCN_SUBMIT:  name = "vcn_submit"; break;
    case RDNA4N_TRACE_EV_VCN_RETIRE:  name = "vcn_retire"; break;
    case RDNA4N_TRACE_EV_OTG_VBLANK:  name = "otg_vblank"; break;
    case RDNA4N_TRACE_EV_OTG_FLIP:    name = "otg_flip"; break;
    case RDNA4N_TRACE_EV_GFXOFF:      name = "gfxoff"; break;
    case RDNA4N_TRACE_EV_DPM:         name = "dpm"; break;
    default: break;
    }
    evPos = pb_write_bytes_field(evBuf, sizeof(evBuf), evPos, 23u, name, strlen(name));
    if (evPos > sizeof(evBuf)) return 0u;

    uint8_t pktBuf[128];
    size_t pktPos = 0u;
    const uint64_t tsNs = (rec.gpu_tsc_ticks != 0ull)
        ? gpu_tsc_to_host_ns(anchor, rec.gpu_tsc_ticks)
        : rec.host_abs_ns;
    // TracePacket.timestamp (field 8, varint)
    pktPos = pb_write_tag(pktBuf, sizeof(pktBuf), pktPos, 8u, 0u);
    pktPos = pb_write_varint(pktBuf, sizeof(pktBuf), pktPos, tsNs);
    // TracePacket.trusted_packet_sequence_id (field 10, varint)
    pktPos = pb_write_tag(pktBuf, sizeof(pktBuf), pktPos, 10u, 0u);
    pktPos = pb_write_varint(pktBuf, sizeof(pktBuf), pktPos, 1ull);
    // TracePacket.track_event (field 11, length-delimited)
    pktPos = pb_write_bytes_field(pktBuf, sizeof(pktBuf), pktPos, 11u, evBuf, evPos);
    if (hadDrops) {
        // TracePacket.previous_packet_dropped (field 42, bool varint = 1)
        pktPos = pb_write_tag(pktBuf, sizeof(pktBuf), pktPos, 42u, 0u);
        pktPos = pb_write_varint(pktBuf, sizeof(pktBuf), pktPos, 1ull);
    }
    if (pktPos > sizeof(pktBuf)) return 0u;

    // Outer Trace.packet (field 1, length-delimited)
    const size_t total = pb_write_bytes_field(out, outCap, 0u, 1u, pktBuf, pktPos);
    return (total <= outCap) ? total : 0u;
}

} // namespace amdgpu::trace_ring
