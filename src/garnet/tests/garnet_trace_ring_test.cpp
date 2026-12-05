// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include <cassert>
#include <cstdio>
#include <vector>

#define GARNET_NATIVE_WIRE_SPEC_ONLY
#include "../src/amd/garnet_trace_ring_pure.h"
#include "../src/GarnetNativeClient.hpp"

int main() {
    using namespace amdgpu::trace_ring;

    // 1. Dual-clock calibration (100 MHz SMUIO Golden TSC -> host ns, forward and backward).
    DualClockAnchor anc { 1000000000ull, 5000000000ull, RDNA4N_TRACE_TSC_HZ };
    assert(gpu_tsc_to_host_ns(anc, 1000000000ull) == 5000000000ull);
    assert(gpu_tsc_to_host_ns(anc, 1100000000ull) == 6000000000ull); // +1 s
    assert(gpu_tsc_to_host_ns(anc, 900000000ull)  == 4000000000ull); // -1 s

    // 2. Lock-free ring push/pop, wraparound, and overflow drop counting.
    std::vector<rdna4n_trace_record> storage(4u);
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

    // 3. Perfetto protobuf encoding with overflow drop marker.
    uint8_t pb[256] {};
    const size_t n = encode_perfetto_record(anc, batch[0], true, pb, sizeof(pb));
    assert(n > 10u && pb[0] == 0x0Au); // field 1 length-delimited Trace.packet

    // 4. ABI 2.1 wire validation for selectors 57 & 58.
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
