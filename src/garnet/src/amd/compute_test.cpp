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

namespace amdgpu {

namespace {

// Verified with `llvm-mc -triple=amdgcn-- -mcpu=gfx1201 -show-encoding` (identical on gfx1200):
//   v_lshlrev_b32_e32 v1, 2, v0                      ; 0x30020082
//   v_add_nc_u32_e32  v2, s2, v0                     ; 0x4a040002
//   global_store_b32  v1, v2, s[0:1] scope:SCOPE_SYS ; 0xee068000, 0x010c0000, 0x00000001
//   s_wait_storecnt   0x0                            ; 0xbfc10000
//   s_endpgm                                         ; 0xbfb00000
alignas(4) constexpr uint32_t kStoreMagicCodeDw[] = {
    0x30020082u,
    0x4a040002u,
    0xee068000u,
    0x010c0000u,
    0x00000001u,
    0xbfc10000u,
    0xbfb00000u,
};

constexpr uint32_t kPM4OpDispatchDirect = 0x15u;
constexpr uint32_t kPM4OpEventWrite     = 0x46u;
constexpr uint32_t kPM4OpAcquireMem     = 0x58u;
constexpr uint32_t kPM4OpSetShReg       = 0x76u;
constexpr uint32_t kShRegBaseByte       = 0xB000u;

} // namespace

const uint8_t *compute_store_magic_code(uint32_t *outBytes) {
    if (outBytes) *outBytes = static_cast<uint32_t>(sizeof(kStoreMagicCodeDw));
    return reinterpret_cast<const uint8_t *>(kStoreMagicCodeDw);
}

uint32_t compute_build_va_dispatch_ib(const DeviceContext &dev, uint32_t *out,
                                      uint32_t capacity, uint64_t codeVa,
                                      uint64_t resultVa) {
    (void)dev;
    if (!out || capacity < 56u || (codeVa & 255ull) != 0ull || (resultVa & 3ull) != 0ull) {
        return 0u;
    }

    uint32_t n = 0;
    auto sh1 = [&](uint32_t byteReg, uint32_t v0) {
        out[n++] = pm4_header(kPM4OpSetShReg, 1u) | 2u; // shader type = compute
        out[n++] = (byteReg - kShRegBaseByte) / 4u;
        out[n++] = v0;
    };
    auto sh2 = [&](uint32_t byteReg, uint32_t v0, uint32_t v1) {
        out[n++] = pm4_header(kPM4OpSetShReg, 2u) | 2u;
        out[n++] = (byteReg - kShRegBaseByte) / 4u;
        out[n++] = v0;
        out[n++] = v1;
    };
    auto sh3 = [&](uint32_t byteReg, uint32_t v0, uint32_t v1, uint32_t v2) {
        out[n++] = pm4_header(kPM4OpSetShReg, 3u) | 2u;
        out[n++] = (byteReg - kShRegBaseByte) / 4u;
        out[n++] = v0;
        out[n++] = v1;
        out[n++] = v2;
    };

    // Program address (shifted >> 8 per GFX12 COMPUTE_PGM_LO/HI).
    sh2(0xB830u, static_cast<uint32_t>(codeVa >> 8), static_cast<uint32_t>(codeVa >> 40));
    // Resource descriptors: VGPRS=0 (8), SGPRS=0, FLOAT_MODE=0xC0; USER_SGPR=3, TIDIG_COMP_CNT=0.
    sh2(0xB848u, 0x000C0000u, (3u << 1));
    sh1(0xB8A0u, 0u);
    // Start and thread group dimensions (32x1x1).
    sh3(0xB810u, 0u, 0u, 0u);
    sh3(0xB81Cu, kComputeThreadsX, 1u, 1u);
    // Resource limits and active SE masks.
    sh3(0xB854u, (1u << 24), 0xFFFFFFFFu, 0xFFFFFFFFu);
    sh2(0xB864u, 0xFFFFFFFFu, 0xFFFFFFFFu);
    // User SGPRs: s[0:1] = resultVa, s2 = kComputeMagic.
    sh3(0xB900u,
        static_cast<uint32_t>(resultVa & 0xFFFFFFFFull),
        static_cast<uint32_t>(resultVa >> 32),
        kComputeMagic);

    // DISPATCH_DIRECT (1x1x1 threadgroup, wave32).
    out[n++] = pm4_header(kPM4OpDispatchDirect, 3u) | 2u;
    out[n++] = 1u;
    out[n++] = 1u;
    out[n++] = 1u;
    out[n++] = 0x8045u;

    // CS_PARTIAL_FLUSH + ACQUIRE_MEM (GL2 WB/INV + L1/I$ INV).
    out[n++] = pm4_header(kPM4OpEventWrite, 0u);
    out[n++] = 0x407u;

    out[n++] = pm4_header(kPM4OpAcquireMem, 6u);
    out[n++] = 0u;
    out[n++] = 0xFFFFFFFFu;
    out[n++] = 0x00FFFFFFu;
    out[n++] = 0u;
    out[n++] = 0u;
    out[n++] = 10u;
    out[n++] = 0xC3B1u;

    return n;
}

kern_return_t compute_dispatch_test(DeviceContext &dev, GMCContext &gmc,
                                    CPContext &cp, ComputeTestResult *out,
                                    bool hsaAbi) {
    (void)hsaAbi;
    if (out) *out = ComputeTestResult{};
    if (!cp.inited || !gmc.vram_alloc.is_inited()) return kIOReturnNotReady;

    const IPVersion gc = dev.ip.getVersion(IPBlock::GC);
    if (gc.major != 12u || gc.minor != 0u) return kIOReturnUnsupported;

    ScopedGfxOffGuard gfxOffGuard(dev);
    if (!gfxOffGuard.ok()) return gfxOffGuard.status();

    // Allocate 3 pages: page 0 = shader, page 1 = result, page 2 = dispatch IB.
    constexpr uint64_t kTotalBytes = 3ull * 4096ull;
    VRAMAllocation block{};
    if (!gmc.vram_alloc.alloc(kTotalBytes, 4096u, &block)) return kIOReturnNoMemory;
    if (block.gpu_va < gmc.vram_start ||
        !bar0_range_ok(dev, block.gpu_va - gmc.vram_start, kTotalBytes)) {
        gmc.vram_alloc.free(block);
        return kIOReturnBadArgument;
    }

    const uint64_t codeVa = block.gpu_va;
    const uint64_t resVa  = block.gpu_va + 4096ull;
    const uint64_t ibVa   = block.gpu_va + 8192ull;
    const uint64_t baseOff = block.gpu_va - gmc.vram_start;

    uint32_t codeBytes = 0;
    const uint8_t *code = compute_store_magic_code(&codeBytes);
    bar0_memset_vram(dev, baseOff, 0xBFB00000u, 4096u);
    bar0_memcpy_to_vram(dev, baseOff, code, codeBytes);
    bar0_memset_vram(dev, baseOff + 4096ull, 0xDEADBEEFu, 4096u);

    uint32_t ib[64] = {};
    const uint32_t ibDw = compute_build_va_dispatch_ib(dev, ib, 64u, codeVa, resVa);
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

    uint32_t wrong = 0;
    for (uint32_t i = 0; i < kComputeThreadsX; ++i) {
        const uint32_t val = RBAR0_32(dev, baseOff + 4096ull + static_cast<uint64_t>(i) * 4ull);
        if (out) out->observed[i] = val;
        if (val != (kComputeMagic + i)) ++wrong;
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
        COMP_LOG("dispatch fence timeout (%#x, %llu us)", kr, (unsigned long long)elapsedUs);
        return kr;
    }
    if (wrong != 0u) {
        COMP_LOG("dispatch verify failed: %u/%u lanes mismatched", wrong, kComputeThreadsX);
        return kIOReturnIOError;
    }
    return kIOReturnSuccess;
}

} // namespace amdgpu
