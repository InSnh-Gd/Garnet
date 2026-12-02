// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for GFX12 image & sampler shader resource descriptor
// (SRD) bitfield encoding and Metal pixel format mapping.

#include <cstdint>
#include <cstdio>

#include "../src/amd/gfx12_descriptors.h"
#include "../src/amd/gfx12_formats.h"

namespace {

struct Suite {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const char *label) {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    }
};

void test_image_and_sampler_srd(Suite &s) {
    // Fixed 4.8 clamping
    s.check(gfx12Fixed4_8(-1.0f) == 0u, "negative LOD clamps to 0");
    s.check(gfx12Fixed4_8(1.5f) == 384u, "1.5 encodes as 384 in 4.8 fixed");
    s.check(gfx12Fixed4_8(25.0f) == 17u * 256u, "overflow LOD clamps to 17.0");

    // 2D 64KB_2D mipmapped texture SRD
    Gfx12ImageDesc desc{};
    desc.gpuAddress = 0x123456789000ull;
    desc.width = 1920u;
    desc.height = 1080u;
    desc.depth = 1u;
    desc.format = kGfx12Fmt_8_8_8_8_UNORM;
    desc.type = kGfx12ImgType2D;
    desc.swizzleMode = kGfx12Swizzle64KB2D;
    desc.baseLevel = 1u;
    desc.numLevels = 4u;
    desc.baseArray = 2u;
    desc.dstSel[0] = kGfx12SelX;
    desc.dstSel[1] = kGfx12SelY;
    desc.dstSel[2] = kGfx12SelZ;
    desc.dstSel[3] = kGfx12SelW;

    uint32_t w[8]{};
    gfx12MakeImageDescriptor(&desc, w);
    const uint64_t addr_out = (static_cast<uint64_t>(w[0]) << 8) |
                              (static_cast<uint64_t>(w[1] & 0xFFu) << 40);
    s.check(addr_out == desc.gpuAddress, "48-bit GPU base address roundtrip");

    const uint32_t width_out = ((w[1] >> 30) | ((w[2] & 0x3FFFu) << 2)) + 1u;
    const uint32_t height_out = ((w[2] >> 14) & 0xFFFFu) + 1u;
    s.check(width_out == 1920u && height_out == 1080u, "width/height bitfield split roundtrip");
    s.check(((w[1] >> 12) & 0x1Fu) == 3u && ((w[1] >> 25) & 0x1Fu) == 1u, "maxMip & baseLevel encoded");
    s.check(((w[1] >> 17) & 0xFFu) == kGfx12Fmt_8_8_8_8_UNORM, "format encoded in word 1");
    s.check(((w[3] >> 15) & 0x1Fu) == 4u && ((w[3] >> 20) & 0x1Fu) == kGfx12Swizzle64KB2D &&
            ((w[3] >> 28) & 0xFu) == kGfx12ImgType2D, "lastLevel, swizzle, and image type encoded");
    s.check(((w[4] >> 16) & 0x3FFFu) == 2u && w[5] == (4u << 20) && w[6] == (1u << 15) && w[7] == 0u,
            "baseArray, PERF_MOD=4, and uncompressed defaults set");

    // Linear texture uses pitchTexels - 1 in word 4
    Gfx12ImageDesc lin = desc;
    lin.swizzleMode = kGfx12SwizzleLinear;
    lin.pitchTexels = 2048u;
    lin.baseArray = 0u;
    gfx12MakeImageDescriptor(&lin, w);
    s.check((w[4] & 0xFFFFu) == 2047u, "linear pitch encodes pitchTexels - 1");

    // Read sampler helper
    uint32_t samp[4]{};
    gfx12MakeReadSampler(samp);
    s.check((samp[0] & 0x7u) == kGfx12WrapClampToEdge && ((samp[0] >> 15) & 1u) == 1u &&
            samp[1] == 0u && samp[2] == 0u && samp[3] == 0u, "read sampler uses unnormalized clamp point");

    // Metal pixel format mapping (BGRA8Unorm = 80, RGBA8Unorm = 70, RGBA16Float = 115)
    uint32_t hw_fmt = 0u;
    uint32_t sel[4]{};
    s.check(gfx12FormatForMetal(80u, &hw_fmt, sel) == 1u && hw_fmt == kGfx12Fmt_8_8_8_8_UNORM &&
            sel[0] == kGfx12SelZ && sel[2] == kGfx12SelX,
            "MTLPixelFormatBGRA8Unorm swaps R/B channels");
    s.check(gfx12FormatForMetal(70u, &hw_fmt, sel) == 1u && hw_fmt == kGfx12Fmt_8_8_8_8_UNORM &&
            sel[0] == kGfx12SelX && sel[2] == kGfx12SelZ,
            "MTLPixelFormatRGBA8Unorm identity swizzle");
    s.check(gfx12FormatForMetal(115u, &hw_fmt, sel) == 1u && hw_fmt == kGfx12Fmt_16_16_16_16_FLOAT,
            "MTLPixelFormatRGBA16Float maps to float16");
    s.check(gfx12FormatForMetal(9999u, &hw_fmt, sel) == 0u, "unknown Metal format returns 0");
}

}  // namespace

int main() {
    Suite s;
    test_image_and_sampler_srd(s);
    std::printf("test_gfx12_descriptors: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
