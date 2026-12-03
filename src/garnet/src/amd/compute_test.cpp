// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_compute_test.cpp, amdgpu_compute_packets.h) and adapted for
// Garnet IOKit kernel execution across GFX 12.0.x (Navi 44 + Navi 48).

#include <string.h>
#include <IOKit/IOLib.h>

#include "compute_test.h"
#include "amdgpu_log.h"
#include "amdgpu_pm4.h"
#include "amdgpu_smu.h"

#define COMP_LOG(fmt, ...) AMDGPU_LOG("compute", fmt, ##__VA_ARGS__)

extern "C" {
extern const uint8_t fw_shader_store_magic[];
extern const size_t  fw_shader_store_magic_size;
extern const uint8_t fw_shader_store_magic_hsa[];
extern const size_t  fw_shader_store_magic_hsa_size;
}

namespace amdgpu {

namespace {

constexpr uint32_t kPM4OpDispatchDirect = 0x15u;
constexpr uint32_t kPM4OpEventWrite     = 0x46u;
constexpr uint32_t kPM4OpSetShReg       = 0x76u;
constexpr uint32_t kPM4OpSetShRegIndex  = 0x9Bu;

// GC[0] register dword offsets (gc_12_0_0_offset.h, BASE_IDX 0).
constexpr uint32_t kRegComputeDispatchInitiator = 0x1BA0u;
constexpr uint32_t kRegComputeNumThreadX        = 0x1BA7u;
constexpr uint32_t kRegComputePgmLo             = 0x1BACu;
constexpr uint32_t kRegComputePgmRsrc1          = 0x1BB2u;
constexpr uint32_t kRegComputeResourceLimits    = 0x1BB5u;
constexpr uint32_t kRegComputeStaticSe0         = 0x1BB6u;
constexpr uint32_t kRegComputeTmpringSize       = 0x1BB8u;
constexpr uint32_t kRegComputeStaticSe2         = 0x1BB9u;
constexpr uint32_t kRegComputePgmRsrc3          = 0x1BC8u;
constexpr uint32_t kRegComputeUserData0         = 0x1BE0u;

// GFX12 Wave32 shader descriptors matching shaders/store_magic{.s,_hsa.s}.
constexpr uint32_t kDirectPgmRsrc1 = 0x600F0000u;
constexpr uint32_t kDirectPgmRsrc2 = 0x00000084u;
constexpr uint32_t kDirectPgmRsrc3 = 0x00000000u;
constexpr uint32_t kHsaPgmRsrc1    = 0xE00F0000u;
constexpr uint32_t kHsaPgmRsrc2    = 0x00000384u;
constexpr uint32_t kHsaPgmRsrc3    = 0x00000010u;

uint32_t build_dispatch_ib(const DeviceContext &dev, uint32_t *out,
                           uint32_t capacity, uint64_t codeVa,
                           uint64_t userDataPtr, bool hsaAbi) {
    if (!out || capacity < 48u || (codeVa & 255ull) != 0ull || (userDataPtr & 3ull) != 0ull) {
        return 0u;
    }
    if (!dev.ip.isResolved(IPBlock::GC, 0)) return 0u;
    const uint32_t firstAbs = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 0, kRegComputeDispatchInitiator);
    if (firstAbs < kGfx12ShRegBase) return 0u;

    auto shIdx = [&](uint32_t gcOff) -> uint32_t {
        return SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 0, gcOff) - kGfx12ShRegBase;
    };

    uint32_t n = 0;
    auto sh1 = [&](uint32_t gcOff, uint32_t v0) {
        out[n++] = pm4_header(kPM4OpSetShReg, 1u) | 2u;
        out[n++] = shIdx(gcOff);
        out[n++] = v0;
    };
    auto sh2 = [&](uint32_t gcOff, uint32_t v0, uint32_t v1) {
        out[n++] = pm4_header(kPM4OpSetShReg, 2u) | 2u;
        out[n++] = shIdx(gcOff);
        out[n++] = v0;
        out[n++] = v1;
    };
    auto sh3 = [&](uint32_t gcOff, uint32_t v0, uint32_t v1, uint32_t v2) {
        out[n++] = pm4_header(kPM4OpSetShReg, 3u) | 2u;
        out[n++] = shIdx(gcOff);
        out[n++] = v0;
        out[n++] = v1;
        out[n++] = v2;
    };
    auto shIdx3_2 = [&](uint32_t gcOff, uint32_t v0, uint32_t v1) {
        out[n++] = pm4_header(kPM4OpSetShRegIndex, 2u) | 2u;
        out[n++] = shIdx(gcOff) | (3u << 28);
        out[n++] = v0;
        out[n++] = v1;
    };

    sh2(kRegComputePgmLo,
        static_cast<uint32_t>(codeVa >> 8),
        static_cast<uint32_t>((codeVa >> 40) & 0xFFu));
    sh2(kRegComputePgmRsrc1,
        hsaAbi ? kHsaPgmRsrc1 : kDirectPgmRsrc1,
        hsaAbi ? kHsaPgmRsrc2 : kDirectPgmRsrc2);
    sh1(kRegComputeResourceLimits, 0u);
    shIdx3_2(kRegComputeStaticSe0, 0xFFFFFFFFu, 0xFFFFFFFFu);
    sh1(kRegComputeTmpringSize, 0u);
    shIdx3_2(kRegComputeStaticSe2, 0xFFFFFFFFu, 0xFFFFFFFFu);
    sh1(kRegComputePgmRsrc3, hsaAbi ? kHsaPgmRsrc3 : kDirectPgmRsrc3);
    sh3(kRegComputeNumThreadX, kComputeThreadsX, 1u, 1u);
    sh2(kRegComputeUserData0,
        static_cast<uint32_t>(userDataPtr & 0xFFFFFFFFull),
        static_cast<uint32_t>(userDataPtr >> 32));

    // DISPATCH_DIRECT (1x1x1 threadgroup, Wave32 | FORCE_START_AT_000 | ORDER_MODE | EN).
    out[n++] = pm4_header(kPM4OpDispatchDirect, 3u) | 2u;
    out[n++] = 1u;
    out[n++] = 1u;
    out[n++] = 1u;
    out[n++] = 0x8045u;

    // CS_PARTIAL_FLUSH (EVENT_TYPE=7, EVENT_INDEX=4).
    out[n++] = pm4_header(kPM4OpEventWrite, 0u);
    out[n++] = 0x407u;

    return n;
}

} // namespace

const uint8_t *compute_store_magic_code(uint32_t *outBytes) {
    if (outBytes) *outBytes = static_cast<uint32_t>(fw_shader_store_magic_size);
    return fw_shader_store_magic;
}

uint32_t compute_build_va_dispatch_ib(const DeviceContext &dev, uint32_t *out,
                                      uint32_t capacity, uint64_t codeVa,
                                      uint64_t userDataPtr) {
    return build_dispatch_ib(dev, out, capacity, codeVa, userDataPtr, false);
}

kern_return_t compute_dispatch_test(DeviceContext &dev, GMCContext &gmc,
                                    CPContext &cp, ComputeTestResult *out,
                                    bool hsaAbi) {
    if (out) *out = ComputeTestResult{};
    if (!cp.inited || !gmc.vram_alloc.is_inited()) return kIOReturnNotReady;

    const IPVersion gc = dev.ip.getVersion(IPBlock::GC);
    if (gc.major != 12u || gc.minor != 0u) return kIOReturnUnsupported;

    const uint8_t *code = hsaAbi ? fw_shader_store_magic_hsa : fw_shader_store_magic;
    const size_t codeSize = hsaAbi ? fw_shader_store_magic_hsa_size : fw_shader_store_magic_size;
    if (!code || codeSize == 0u || codeSize > 4096u) return kIOReturnNotReady;

    ScopedGfxOffGuard gfxOffGuard(dev);
    if (!gfxOffGuard.ok()) return gfxOffGuard.status();

    // Allocate 4 pages: page 0 = shader, page 1 = result, page 2 = dispatch IB, page 3 = HSA kernarg.
    constexpr uint64_t kTotalBytes = 4ull * 4096ull;
    VRAMAllocation block{};
    if (!gmc.vram_alloc.alloc(kTotalBytes, 4096u, &block)) return kIOReturnNoMemory;
    if (block.gpu_va < gmc.vram_start ||
        !bar0_range_ok(dev, block.gpu_va - gmc.vram_start, kTotalBytes)) {
        gmc.vram_alloc.free(block);
        return kIOReturnBadArgument;
    }

    const uint64_t codeVa    = block.gpu_va;
    const uint64_t resVa     = block.gpu_va + 4096ull;
    const uint64_t ibVa      = block.gpu_va + 8192ull;
    const uint64_t kernargVa = block.gpu_va + 12288ull;
    const uint64_t baseOff   = block.gpu_va - gmc.vram_start;

    bar0_memset_vram(dev, baseOff, 0xBFB00000u, 4096u);
    bar0_memcpy_to_vram(dev, baseOff, code, codeSize);
    bar0_memset_vram(dev, baseOff + 4096ull, 0xDEADBEEFu, 4096u);
    if (hsaAbi) {
        bar0_memset_vram(dev, baseOff + 12288ull, 0u, 4096u);
        WBAR0_64(dev, baseOff + 12288ull, resVa);
    }

    const uint64_t userPtr = hsaAbi ? kernargVa : resVa;
    uint32_t ib[64] = {};
    const uint32_t ibDw = build_dispatch_ib(dev, ib, 64u, codeVa, userPtr, hsaAbi);
    if (ibDw == 0u) {
        gmc.vram_alloc.free(block);
        return kIOReturnBadArgument;
    }
    bar0_memcpy_to_vram(dev, baseOff + 8192ull, ib, static_cast<size_t>(ibDw) * 4u);
    amdgpu_hdp_flush(dev);

    uint32_t fence = 0;
    kern_return_t kr = cp_submit_ib(dev, cp, ibVa, ibDw, 0u, &fence);
    if (kr != kIOReturnSuccess) {
        gmc.vram_alloc.free(block);
        return kr;
    }

    uint64_t obs = 0, elapsedUs = 0;
    kr = cp_wait_fence(cp, fence, 2000000ull, &obs, &elapsedUs);

    const uint32_t expectedMagic = hsaAbi ? kComputeHsaMagic : kComputeMagic;
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < kComputeThreadsX; ++i) {
        const uint32_t val = RBAR0_32(dev, baseOff + 4096ull + static_cast<uint64_t>(i) * 4ull);
        if (out) out->observed[i] = val;
        if (val != (expectedMagic + i)) ++wrong;
    }

    gmc.vram_alloc.free(block);

    if (out) {
        out->ib_test_passed   = (kr == kIOReturnSuccess);
        out->fence_landed     = (kr == kIOReturnSuccess);
        out->fence_expected   = fence;
        out->lanes_checked    = kComputeThreadsX;
        out->lanes_mismatched = wrong;
        out->elapsed_us       = elapsedUs;
    }

    if (kr != kIOReturnSuccess) {
        COMP_LOG("dispatch(%s) fence timeout (%#x, %llu us)",
                 hsaAbi ? "hsa" : "direct", kr, (unsigned long long)elapsedUs);
        return kr;
    }
    if (wrong != 0u) {
        COMP_LOG("dispatch(%s) verify failed: %u/%u lanes mismatched (want %#x got %#x)",
                 hsaAbi ? "hsa" : "direct", wrong, kComputeThreadsX,
                 expectedMagic, out ? out->observed[0] : 0u);
        return kIOReturnIOError;
    }
    return kIOReturnSuccess;
}

} // namespace amdgpu
