// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>

#define GARNET_NATIVE_WIRE_SPEC_ONLY
#include "../src/amd/garnet_trace_ring_pure.h"
#include "../src/GarnetNativeClient.hpp"

int main() {
    using namespace amdgpu::trace_ring;

    // 1. Pure 64-bit dual-clock calibration: 100 MHz fast path, non-100 MHz general path,
    //    large-rate right-shift scaling, and backward-underflow / overflow saturation.
    DualClockAnchor anc { 1000000000ull, 5000000000ull, RDNA4N_TRACE_TSC_HZ };
    assert(gpu_tsc_to_host_ns(anc, 1000000000ull) == 5000000000ull);
    assert(gpu_tsc_to_host_ns(anc, 1100000000ull) == 6000000000ull); // +1 s @ 100 MHz
    assert(gpu_tsc_to_host_ns(anc, 900000000ull)  == 4000000000ull); // -1 s @ 100 MHz

    DualClockAnchor anc27 { 27000000ull, 10000000000ull, 27000000ull }; // 27 MHz
    assert(gpu_tsc_to_host_ns(anc27, 54000000ull) == 11000000000ull);   // +1 s
    assert(gpu_tsc_to_host_ns(anc27, 40500000ull) == 10500000000ull);   // +0.5 s
    assert(gpu_tsc_to_host_ns(anc27, 13500000ull) == 9500000000ull);    // -0.5 s

    DualClockAnchor ancHigh { 0ull, 1000ull, 50000000000ull }; // 50 GHz (triggers shift path)
    assert(gpu_tsc_to_host_ns(ancHigh, 25000000000ull) == 500001000ull); // +0.5 s

    // 2. Vyukov bounded MPSC ring push/pop, wraparound, and overflow drop counting.
    std::vector<RingSlot> storage(4u);
    RingState ring {};
    assert(!ring.push(rdna4n_trace_record {})); // detached = zero-alloc fail closed

    ring.attach(storage.data(), 4u, anc);
    for (uint32_t i = 0u; i < 6u; ++i) {
        rdna4n_trace_record rec {};
        rec.gpu_tsc_ticks = anc.gpuTscTicks + static_cast<uint64_t>(i) * 100000ull;
        rec.event_type = RDNA4N_TRACE_EV_GFX_SUBMIT;
        rec.engine_id = i;
        rec.seqno = i + 1u;
        const bool ok = ring.push(rec);
        assert(ok == (i < 4u));
    }
    assert(ring.dropped_count() == 2ull);

    rdna4n_trace_record batch[8] {};
    const uint32_t got = ring.pop_batch(batch, 8u);
    assert(got == 4u);
    assert(batch[0].seqno == 1ull && batch[3].seqno == 4ull);
    assert(ring.pop_batch(batch, 8u) == 0u);

    // 3. 4-producer + 1-consumer MPSC stress test under ASan+UBSan:
    //    zero torn, duplicate, or uncommitted records across wraparounds.
    {
        constexpr uint32_t kNumProducers = 4u;
        constexpr uint32_t kPerProducer  = 4000u;
        std::vector<RingSlot> mpscStorage(256u);
        RingState mpsc {};
        mpsc.attach(mpscStorage.data(), 256u, anc);

        std::atomic<uint32_t> producersDone { 0u };
        std::atomic<uint64_t> pushedTotal   { 0ull };

        std::vector<std::thread> producers;
        producers.reserve(kNumProducers);
        for (uint32_t p = 0u; p < kNumProducers; ++p) {
            producers.emplace_back([&, p]() {
                for (uint32_t i = 1u; i <= kPerProducer; ++i) {
                    rdna4n_trace_record r {};
                    r.gpu_tsc_ticks = anc.gpuTscTicks + static_cast<uint64_t>(i) * 100ull;
                    r.host_abs_ns   = anc.hostAbsNs + static_cast<uint64_t>(i) * 1000ull;
                    r.event_type    = RDNA4N_TRACE_EV_GFX_SUBMIT;
                    r.engine_id     = p;
                    r.session_id    = p + 100u;
                    r.seqno         = i;
                    r.arg0          = (static_cast<uint64_t>(p) << 32u) | i;
                    r.arg1          = ~r.arg0;
                    if (mpsc.push(r)) {
                        pushedTotal.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
                producersDone.fetch_add(1u, std::memory_order_release);
            });
        }

        uint64_t seenTotal = 0ull;
        uint64_t lastPerProd[kNumProducers] {};
        rdna4n_trace_record outBuf[63] {};
        for (;;) {
            const uint32_t n = mpsc.pop_batch(outBuf, 63u);
            for (uint32_t i = 0u; i < n; ++i) {
                const auto &r = outBuf[i];
                assert(r.engine_id < kNumProducers);
                assert(r.session_id == r.engine_id + 100u);
                assert(r.seqno >= 1ull && r.seqno <= kPerProducer);
                assert(r.arg0 == ((static_cast<uint64_t>(r.engine_id) << 32u) | r.seqno));
                assert(r.arg1 == ~r.arg0); // catches any torn write across fields
                assert(r.seqno > lastPerProd[r.engine_id]); // per-producer strict order, no duplicates
                lastPerProd[r.engine_id] = r.seqno;
                ++seenTotal;
            }
            if (n == 0u && producersDone.load(std::memory_order_acquire) == kNumProducers) {
                const uint32_t tail = mpsc.pop_batch(outBuf, 63u);
                for (uint32_t i = 0u; i < tail; ++i) {
                    const auto &r = outBuf[i];
                    assert(r.engine_id < kNumProducers);
                    assert(r.session_id == r.engine_id + 100u);
                    assert(r.arg0 == ((static_cast<uint64_t>(r.engine_id) << 32u) | r.seqno));
                    assert(r.arg1 == ~r.arg0);
                    assert(r.seqno > lastPerProd[r.engine_id]);
                    lastPerProd[r.engine_id] = r.seqno;
                    ++seenTotal;
                }
                if (tail == 0u) break;
            }
        }
        for (auto &t : producers) t.join();
        assert(seenTotal == pushedTotal.load(std::memory_order_relaxed));
        assert(seenTotal + mpsc.dropped_count() == static_cast<uint64_t>(kNumProducers) * kPerProducer);
    }

    // 4. Perfetto protobuf encoding with overflow drop marker.
    uint8_t pb[256] {};
    const size_t n = encode_perfetto_record(anc, batch[0], true, pb, sizeof(pb));
    assert(n > 10u && pb[0] == 0x0Au); // field 1 length-delimited Trace.packet

    // 5. ABI 2.1 wire validation for selectors 57 & 58.
    assert(GARNET_NATIVE_ABI_MINOR == 1u);
    assert(garnet::native_abi::selector_wire_args_ok(
        RDNA4N_SEL_TRACE_CTRL, 0u, 0u, sizeof(rdna4n_trace_ctrl_in),
        sizeof(rdna4n_trace_ctrl_out), true, true));
    assert(garnet::native_abi::selector_wire_args_ok(
        RDNA4N_SEL_TRACE_READ, 0u, 0u, 0u,
        sizeof(rdna4n_trace_read_out), false, true));

    std::printf("garnet_trace_ring_test PASS\n");
    return 0;
}
