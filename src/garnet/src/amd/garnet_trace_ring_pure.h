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

constexpr uint32_t kRingBytes   = 4u * 1024u * 1024u;
constexpr uint32_t kRingEntries = kRingBytes / RDNA4N_TRACE_RECORD_BYTES; // 65536
constexpr uint32_t kRingMask    = kRingEntries - 1u;

static_assert((kRingEntries & (kRingEntries - 1u)) == 0u, "kRingEntries must be power of 2");

struct DualClockAnchor {
    uint64_t gpuTscTicks { 0ull };
    uint64_t hostAbsNs   { 0ull };
    uint64_t tscHz       { RDNA4N_TRACE_TSC_HZ };
};

// Convert a 100 MHz SMUIO Golden TSC tick sample to calibrated host nanoseconds
// using 128-bit integer math (no floating point in kernel).
inline uint64_t gpu_tsc_to_host_ns(const DualClockAnchor &a, uint64_t gpuTicks) {
    if (a.tscHz == 0ull || gpuTicks == 0ull) return a.hostAbsNs;
    if (gpuTicks >= a.gpuTscTicks) {
        const uint64_t deltaTicks = gpuTicks - a.gpuTscTicks;
        const uint64_t deltaNs = static_cast<uint64_t>(
            (static_cast<unsigned __int128>(deltaTicks) * 1000000000ull) / a.tscHz);
        return a.hostAbsNs + deltaNs;
    }
    const uint64_t deltaTicks = a.gpuTscTicks - gpuTicks;
    const uint64_t deltaNs = static_cast<uint64_t>(
        (static_cast<unsigned __int128>(deltaTicks) * 1000000000ull) / a.tscHz);
    return (a.hostAbsNs > deltaNs) ? (a.hostAbsNs - deltaNs) : 0ull;
}

// Single-consumer / multi-producer lock-free ring buffer backed by caller-owned storage.
struct RingState {
    rdna4n_trace_record *slots      { nullptr };
    uint32_t             capacity   { 0u };
    uint32_t             mask       { 0u };
    uint64_t             writeIdx   { 0ull };
    uint64_t             readIdx    { 0ull };
    uint64_t             dropped    { 0ull };
    DualClockAnchor      anchor     {};

    void attach(rdna4n_trace_record *buf, uint32_t entries, const DualClockAnchor &anc) {
        slots = buf;
        capacity = entries;
        mask = (entries > 0u) ? (entries - 1u) : 0u;
        __atomic_store_n(&writeIdx, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&readIdx, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&dropped, 0ull, __ATOMIC_RELEASE);
        anchor = anc;
    }

    void detach() {
        slots = nullptr;
        capacity = 0u;
        mask = 0u;
    }

    bool push(const rdna4n_trace_record &rec) {
        if (!slots || capacity == 0u) return false;
        uint64_t w = __atomic_load_n(&writeIdx, __ATOMIC_ACQUIRE);
        for (;;) {
            const uint64_t r = __atomic_load_n(&readIdx, __ATOMIC_ACQUIRE);
            if (w - r >= static_cast<uint64_t>(capacity)) {
                __atomic_fetch_add(&dropped, 1ull, __ATOMIC_RELAXED);
                return false;
            }
            if (__atomic_compare_exchange_n(&writeIdx, &w, w + 1ull, true,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                break;
            }
        }
        slots[static_cast<uint32_t>(w) & mask] = rec;
        return true;
    }

    uint32_t pop_batch(rdna4n_trace_record *out, uint32_t maxCount) {
        if (!slots || !out || maxCount == 0u || capacity == 0u) return 0u;
        uint64_t r = __atomic_load_n(&readIdx, __ATOMIC_ACQUIRE);
        const uint64_t w = __atomic_load_n(&writeIdx, __ATOMIC_ACQUIRE);
        if (w <= r) return 0u;
        uint64_t avail = w - r;
        if (avail > static_cast<uint64_t>(capacity)) {
            const uint64_t skip = avail - static_cast<uint64_t>(capacity);
            r += skip;
            avail = capacity;
        }
        const uint32_t n = (avail < static_cast<uint64_t>(maxCount))
            ? static_cast<uint32_t>(avail) : maxCount;
        for (uint32_t i = 0u; i < n; ++i) {
            out[i] = slots[static_cast<uint32_t>(r + i) & mask];
        }
        __atomic_store_n(&readIdx, r + n, __ATOMIC_RELEASE);
        return n;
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
