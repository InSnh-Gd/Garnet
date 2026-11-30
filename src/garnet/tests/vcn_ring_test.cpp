#include "garnet_vcn_ring.h"
#include "GarnetNativeABI.h"

#include <cstdio>
#include <cstring>

using namespace amdgpu::vcn5;

static bool check(bool ok, const char *message) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", message);
    return ok;
}

static bool test_decode_frame() {
    constexpr uint32_t flags = 0x100a0d;
    constexpr uint64_t messageVa = 0x30000, sessionVa = 0x40000, contextVa = 0x60000;
    constexpr uint64_t targetVa = 0x80000, bitstreamVa = 0x90000, currentVa = 0xa0000, referenceVa = 0xb0000;
    struct Input {
        uint32_t frame[43 + 9 * 16];
        uint32_t descriptor[1003];
        uint32_t scaling[5184];
        bool readReference;
        bool writeTarget;
        bool writeCurrent = true;
        bool readTarget = true;
    } input {{16, 0x30000001, 3, 156, 140, 1, flags}, {}, {0x01020304u}, true, true};
    input.frame[8] = messageVa;
    input.frame[12] = targetVa;
    input.frame[14] = sessionVa;
    input.frame[16] = bitstreamVa;
    input.frame[18] = contextVa;
    input.frame[28] = messageVa + 0x700;

    constexpr uint32_t header[] = {40, 1552, 3, 1, 1, 0,
        2, 72, 188, 0, 6, 428, 1124, 0, 0x10, 260, 168, 0};
    std::memcpy(input.descriptor, header, sizeof(header));
    uint32_t *decode = input.descriptor + 18;
    decode[0] = 7;
    decode[1] = 1;
    decode[2] = 256;
    decode[3] = 16;
    decode[4] = 4096;
    decode[6] = 6144;
    decode[9] = 0x3000;
    decode[10] = 128 * 1024;
    decode[17] = flags & ~0x100000u;
    decode[18] = 256;
    decode[19] = 16;
    decode[21] = 1;
    decode[22] = 3;
    decode[25] = 256;
    decode[26] = 128;
    decode[29] = 3;
    decode[36] = 4096;
    decode[40] = 1;
    decode[41] = 128;
    const uint32_t dpb[] = {0, 256, 16, 4096, 128, 8, 2048, 1, currentVa, 0, referenceVa};
    std::memcpy(input.descriptor + 65, dpb, sizeof(dpb));
    uint32_t *avc = input.descriptor + 428 / 4;
    avc[4] = 1;
    avc[5] = 1u << 16;
    avc[468 / 4] = 1;
    avc[472 / 4] = 0xffffff00u;

    const IbMappings mappings {
        [](void *opaque, uint64_t address, uint32_t bytes, uint32_t *dest) {
            if (address != 0x10000 || bytes > sizeof(Input::frame)) return false;
            std::memcpy(dest, static_cast<Input *>(opaque)->frame, bytes);
            return true;
        },
        [](void *opaque, uint64_t address, uint32_t bytes, uint32_t *dest) {
            auto &fixture = *static_cast<Input *>(opaque);
            if (address == messageVa && (bytes == 24 || bytes == fixture.descriptor[1]))
                std::memcpy(dest, fixture.descriptor, bytes);
            else if (address == messageVa + 0x700 &&
                     bytes == (fixture.descriptor[10] == 6 ? 224 : fixture.descriptor[10] == 0x0d ? 992 : 2560))
                std::memcpy(dest, fixture.scaling, bytes);
            else if ((address == messageVa + 0x1000 || address == messageVa + 0xf00 || address == messageVa + 0x1200) &&
                     bytes == sizeof(fixture.scaling))
                std::memcpy(dest, fixture.scaling, bytes);
            else return false;
            return true;
        },
        [](void *opaque, uint64_t address, uint32_t bytes) {
            const auto &fixture = *static_cast<Input *>(opaque);
            return address == targetVa && bytes <= 12288 && fixture.writeTarget;
        },
        [](void *opaque, uint64_t address, uint32_t bytes) {
            return (address == sessionVa && bytes == 128 * 1024) || (address == contextVa && bytes && bytes <= 36688896) ||
                   (address == targetVa && bytes <= 12288 && static_cast<Input *>(opaque)->writeTarget &&
                    static_cast<Input *>(opaque)->readTarget) ||
                   ((address == currentVa || address == currentVa + 4096) && bytes <= 12288 &&
                    static_cast<Input *>(opaque)->writeCurrent);
        },
        &input,
        [](void *opaque, uint64_t address, uint32_t bytes) {
            return (address == bitstreamVa && bytes == 4096) ||
                   (address >= targetVa && address < targetVa + 12288 && bytes <= targetVa + 12288 - address &&
                    static_cast<Input *>(opaque)->readTarget) ||
                   ((address == referenceVa || address == referenceVa + 4096 || address == referenceVa + 8192) &&
                    bytes <= 12288 &&
                    static_cast<Input *>(opaque)->readReference);
        },
    };
    const IbRange range {0x10000, 39 * sizeof(uint32_t)};
    uint32_t sealed[2048] {};
    BatchUsage usage {};
    auto stage = [&] { return stage_video_ibs(&range, 1, sealed, 1024, 0x2000, 1u << 3, mappings, usage); };
    const auto staged = stage();
    input.scaling[0] = 0;
    bool ok = check(staged == 39 && usage.engines == (1u << 3) && usage.codecs == RDNA4N_VIDEO_DISABLE_AVC &&
                    sealed[8] == 0x2800 && sealed[28] == 0x2f00 &&
                    sealed[(0x800 + 300) / 4] == referenceVa && sealed[0xf00 / 4] == 0x01020304u,
                    "decode snapshots the indexed message and scaling table in the private arena");
    decode[21] = 2;
    decode[28] = 2;
    ok &= check(stage() == 39 && usage.engines == (1u << 3),
                "decode accepts tiled ADDR3 4KB_2D DPB and destination surfaces");
    decode[21] = 1;
    decode[28] = 0;
    input.readReference = false;
    ok &= check(!stage() && !usage.engines && !usage.codecs, "decode rejects a reference without read access to both planes");
    input.readReference = true;
    input.writeTarget = false;
    ok &= check(!stage() && !usage.engines, "decode rejects a destination without write access");
    input.writeTarget = true;
    decode[9] = 0x2fff;
    ok &= check(!stage() && !usage.engines, "decode rejects a mapped AVC context too small for the coded extent and DPB");
    decode[9] = 0x3000;
    avc[468 / 4] = 2;
    ok &= check(!stage() && !usage.engines, "decode rejects AVC and DPB reference counts that disagree");
    avc[468 / 4] = 1;
    input.descriptor[11] = 264;
    ok &= check(!stage() && !usage.engines, "decode rejects an overlapping indexed payload");

    input.descriptor[1] = 724;
    input.descriptor[10] = 0x0d;
    input.descriptor[11] = 428;
    input.descriptor[12] = 296;
    decode[0] = 0x10;
    decode[6] = 12288;
    decode[9] = 0x9000;
    decode[36] = 8192;
    input.descriptor[65 + 3] = 8192;
    input.descriptor[65 + 6] = 4096;
    std::memset(avc, 0, 296);
    auto *hevc = reinterpret_cast<uint8_t *>(avc);
    hevc[8] = 1;
    hevc[9] = hevc[10] = 2;
    std::memset(hevc + 125, 0x7f, 15);
    std::memset(hevc + 204, 0xff, 24);
    hevc[236] = 0xff;
    hevc[238] = hevc[239] = 1;
    input.scaling[247] = 0xaabbccdd;
    const auto hevcStaged = stage();
    ok &= check(hevcStaged == 39 && usage.engines == (1u << 3) && usage.codecs == RDNA4N_VIDEO_DISABLE_HEVC &&
                    sealed[28] == 0x2b00 &&
                    sealed[0xb00 / 4 + 247] == 0xaabbccdd,
                    "10-bit HEVC decode snapshots the complete scaling table in the private arena");
    decode[36] = 4096;
    ok &= check(!stage() && !usage.engines, "10-bit HEVC decode rejects overlapping destination planes");
    decode[36] = 8192;
    hevc[204] = 1;
    ok &= check(!stage() && !usage.engines, "HEVC rejects a reference index outside the sealed DPB");

    input.frame[6] = 0x10180d;
    input.frame[24] = input.frame[28];
    input.frame[28] = 0;
    input.descriptor[1] = 548;
    input.descriptor[10] = 0x0e;
    input.descriptor[12] = 120;
    decode[0] = 0x11;
    decode[6] = 6144;
    decode[9] = 0xa60000;
    decode[17] = 0x180d;
    decode[36] = 4096;
    std::memcpy(input.descriptor + 65, dpb, sizeof(dpb));
    input.descriptor[65 + 7] = 8;
    input.descriptor[65 + 10] = 0;
    std::memset(avc, 0, 120);
    auto *vp9 = reinterpret_cast<uint8_t *>(avc);
    vp9[82] = 1;
    for (uint8_t index = 0; index < 8; ++index) vp9[83 + index] = index + 1;
    std::memset(vp9 + 91, 0x7f, 3);
    avc[108 / 4] = 512;
    avc[112 / 4] = 128;
    input.scaling[0] = 0xaabbccdd;
    auto stageVp9 = [&] { return stage_video_ibs(&range, 1, sealed, 2048, 0x2000, 1u << 3, mappings, usage); };
    const auto vp9Staged = stageVp9();
    ok &= check(vp9Staged == 39 && usage.engines == (1u << 3) && usage.codecs == RDNA4N_VIDEO_DISABLE_VP9 && sealed[24] == 0x3300 &&
                    sealed[0x1300 / 4] == 0xaabbccdd,
                    "VP9 decode snapshots the probability table in the private arena");
    avc[108 / 4] = 4096;
    ok &= check(!stageVp9() && !usage.engines, "VP9 rejects a compressed header beyond the bitstream range");
    avc[108 / 4] = 512;
    vp9[91] = 2;
    ok &= check(!stageVp9() && !usage.engines, "VP9 rejects a named reference without a mapped DPB entry");

    uint32_t sealedAv1[7168] {};
    input.frame[24] = messageVa + 0x1000;
    input.descriptor[1] = sizeof(input.descriptor);
    input.descriptor[10] = 0x11;
    input.descriptor[12] = 3584;
    decode[0] = 0x13;
    decode[9] = 36688896;
    std::memset(avc, 0, 3584);
    auto *av1 = reinterpret_cast<uint8_t *>(avc);
    av1[45] = av1[46] = av1[49] = 1;
    avc[52 / 4] = 0xff;
    avc[60 / 4 + 1] = 4;
    avc[320 / 4 + 1] = 1;
    avc[580 / 4] = avc[588 / 4] = avc[596 / 4] = 256;
    avc[584 / 4] = avc[592 / 4] = 16;
    av1[600] = 8;
    for (uint8_t index = 0; index < 8; ++index) {
        av1[602 + index] = index + 1;
        input.descriptor[65 + 10 + index] = referenceVa;
    }
    std::memset(av1 + 644, 0x7f, 7);
    avc[1528 / 4] = 128;
    avc[1528 / 4 + 1] = 512;
    av1[1004] = 1;
    av1[1076] = 8;
    av1[1152] = 6;
    input.scaling[5183] = 0x1292;
    const auto stageAv1 = [&] {
        return stage_video_ibs(&range, 1, sealedAv1, 7168, 0x2000, 1u << 3, mappings, usage);
    };
    ok &= check(stageAv1() == 39 && usage.codecs == RDNA4N_VIDEO_DISABLE_AV1 && sealedAv1[24] == 0x3f00 &&
                sealedAv1[0x1f00 / 4 + 5183] == 0x1292, "AV1 stages its complete linear DPB and grain table");
    std::memset(input.descriptor + 65 + 10, 0, 8 * sizeof(uint32_t));
    ok &= check(stageAv1() == 39, "AV1 Tier 2 accepts unused DPB slots on an intra frame");
    avc[1528 / 4 + 1] = 4096;
    ok &= check(!stageAv1() && !usage.codecs, "AV1 refuses a tile that overruns the submitted bitstream");
    avc[1528 / 4 + 1] = 512;
    av1[1033] = 15;
    ok &= check(!stageAv1() && !usage.codecs, "AV1 refuses overflowing film-grain point counts");

    av1[1033] = 0;
    std::memmove(input.descriptor + 14, decode, 188);
    std::memmove(input.descriptor + 61, avc, 3584);
    decode = input.descriptor + 14;
    input.descriptor[1] = 3828;
    input.descriptor[2] = 2;
    input.descriptor[7] = 56;
    input.descriptor[11] = 244;
    decode[1] = 0x200;
    decode[17] = 0x20180d;
    decode[21] = 0;
    decode[28] = 1;
    input.frame[6] = 0x30180d;
    input.frame[24] = messageVa + 0xf00;
    const IbRange tier3Range {0x10000, sizeof(input.frame)};
    input.frame[3] = tier3Range.bytes;
    input.frame[39] = tier3Range.bytes - 39 * sizeof(uint32_t);
    input.frame[40] = 0xc;
    input.frame[41] = input.frame[39] - 8;
    input.frame[42] = 9;
    for (uint32_t slot = 0; slot < 9; ++slot) {
        uint32_t *ref = input.frame + 43 + 16 * slot;
        const uint32_t luma = slot ? referenceVa : currentVa;
        const uint32_t planes[] = {slot, 256, 16, 4096, 0, luma, 128, 8, 2048, 0, luma + 4096};
        std::memcpy(ref, planes, sizeof(planes));
    }
    const auto stageTier3 = [&](size_t words) {
        return stage_video_ibs(&tier3Range, 1, sealedAv1, words, 0x2000, 1u << 3, mappings, usage);
    };
    constexpr size_t arenaWords = sizeof(sealedAv1) / sizeof(*sealedAv1);
    ok &= check(stageTier3(arenaWords) == sizeof(input.frame) / sizeof(*input.frame) &&
                usage.codecs == RDNA4N_VIDEO_DISABLE_AV1 && sealedAv1[24] == 0x3f00 &&
                sealedAv1[0x1f00 / 4 + 5183] == 0x1292, "AV1 Tier 3 seals the message and complete probability table");
    ok &= check(!stageTier3(6144) && !usage.engines, "AV1 Tier 3 descriptors cannot overlap the staged IB");
    input.writeCurrent = false;
    ok &= check(!stageTier3(arenaWords) && !usage.engines, "AV1 Tier 3 requires writable current reference planes");
    input.writeCurrent = true;
    input.frame[43 + 16 + 10] = referenceVa;
    ok &= check(!stageTier3(arenaWords) && !usage.engines, "AV1 Tier 3 rejects overlapping reference planes");
    input.frame[3] = (43 + 16) * sizeof(uint32_t);
    input.frame[39] = input.frame[3] - 39 * sizeof(uint32_t);
    input.frame[41] = input.frame[39] - 8;
    input.frame[42] = 1;
    const IbRange intraRange {tier3Range.address, input.frame[3]};
    const auto stageIntra = [&] {
        return stage_video_ibs(&intraRange, 1, sealedAv1, arenaWords, 0x2000, 1u << 3, mappings, usage);
    };
    ok &= check(stageIntra() == 59, "AV1 Tier 3 accepts an intra frame with only its setup slot bound");
    av1 = reinterpret_cast<uint8_t *>(input.descriptor + 61);
    av1[644] = 1;
    ok &= check(!stageIntra() && !usage.engines, "AV1 Tier 3 requires backing for each named reference");
    constexpr uint32_t mesaAv1Fields[][2] = {
        {61, 0x80000105}, {64, 0x07000000}, {71, 0x01000000}, {72, 0x00010101}, {73, 0x00000100},
        {74, 0xff}, {77, 4}, {142, 1}, {206, 256}, {207, 16}, {208, 256}, {209, 16}, {210, 256},
        {211, 0x02010008}, {212, 0x06050403}, {213, 0x00000807}, {222, 0x7f7f7f7f}, {223, 0x007f7f7f},
        {292, 3}, {311, 0x00ff0000}, {443, 128}, {444, 512},
    };
    std::memset(av1, 0, 3584);
    std::memset(input.scaling, 0, sizeof(input.scaling));
    for (const auto &field : mesaAv1Fields) input.descriptor[field[0]] = field[1];
    input.frame[24] = messageVa + 0x1200;
    input.frame[3] = (43 + 8 * 16) * sizeof(uint32_t);
    input.frame[39] = input.frame[3] - 39 * sizeof(uint32_t);
    input.frame[41] = input.frame[39] - 8;
    input.frame[42] = 8;
    for (uint32_t slot = 1; slot <= 8; ++slot) {
        const uint32_t planes[] = {slot, 256, 16, 4096, 0, targetVa, 128, 8, 2048, 0, targetVa + 4096};
        std::memcpy(input.frame + 43 + 16 * (slot - 1), planes, sizeof(planes));
    }
    const auto stageCoincident = [&] {
        const IbRange coincidentRange {tier3Range.address, input.frame[3]};
        return stage_video_ibs(&coincidentRange, 1, sealedAv1, arenaWords, 0x2000, 1u << 3, mappings, usage);
    };
    ok &= check(stageCoincident() == 171, "AV1 Tier 3 accepts a tiled destination shared with its omitted setup slot");
    uint32_t coincidentPlanes[16];
    std::memcpy(coincidentPlanes, input.frame + 43, sizeof(coincidentPlanes));
    const uint32_t distinctReference[] = {1, 512, 16, 8192, 0, referenceVa, 256, 8, 4096, 0, referenceVa + 8192};
    std::memcpy(input.frame + 43, distinctReference, sizeof(distinctReference));
    decode[18] = 512;
    decode[41] = 256;
    av1[14] = av1[644] = 1;
    ok &= check(stageCoincident() == 171, "AV1 Tier 3 accepts a reference with a different pitch than the coincident destination");
    av1[14] = 0;
    av1[644] = 0x7f;
    decode[18] = 256;
    decode[41] = 128;
    std::memcpy(input.frame + 43, coincidentPlanes, sizeof(coincidentPlanes));
    input.frame[3] = 43 * sizeof(uint32_t);
    input.frame[39] = 16;
    input.frame[41] = 8;
    input.frame[42] = 0;
    ok &= check(stageCoincident() == 43, "AV1 Tier 3 can derive empty-list DB geometry from the tiled destination");
    input.readTarget = false;
    ok &= check(!stageCoincident() && !usage.engines, "AV1 Tier 3 requires read/write access for implicit reference writeback");
    input.readTarget = true;
    decode[19] *= 2;
    ok &= check(!stageCoincident() && !usage.engines, "AV1 Tier 3 rejects empty-list DB geometry extending into chroma");
    decode[19] /= 2;
    decode[6] = 12288;
    decode[36] = 8192;
    input.descriptor[225] = 0x02020000;
    input.descriptor[310] = 0x00000101;
    input.frame[3] = (43 + 8 * 16) * sizeof(uint32_t);
    input.frame[39] = input.frame[3] - 39 * sizeof(uint32_t);
    input.frame[41] = input.frame[39] - 8;
    input.frame[42] = 8;
    for (uint32_t slot = 0; slot < input.frame[42]; ++slot) {
        auto *ref = input.frame + 43 + 16 * slot;
        ref[3] = 8192;
        ref[8] = 4096;
        ref[10] = targetVa + 8192;
    }
    ok &= check(stageCoincident() == 171, "AV1 Tier 3 accepts Mesa's coincident P010 reference geometry");

    std::memmove(input.descriptor + 107, input.descriptor + 61, 3584);
    std::memmove(input.descriptor + 18, decode, 188);
    decode = input.descriptor + 18;
    input.descriptor[1] = sizeof(input.descriptor);
    input.descriptor[2] = 3;
    input.descriptor[7] = 72;
    input.descriptor[11] = 428;
    const uint32_t mesaP012Dpb[] = {0x10, 260, 168, 0};
    std::memcpy(input.descriptor + 14, mesaP012Dpb, sizeof(mesaP012Dpb));
    std::memset(input.descriptor + 65, 0, 168);
    const uint32_t p012Planes[] = {0, 256, 16, 8192, 128, 8, 4096, 8, currentVa, 0};
    std::memcpy(input.descriptor + 65, p012Planes, sizeof(p012Planes));
    for (uint32_t slot = 0; slot < 8; ++slot) input.descriptor[75 + slot] = targetVa;
    decode[1] = 1;
    decode[17] = 0x180d;
    decode[21] = 1;
    decode[28] = 0;
    input.descriptor[110] = 0x07000002;
    input.descriptor[271] = 0x04040000;
    input.frame[3] = range.bytes;
    input.frame[6] = 0x10180d;
    ok &= check(stageAv1() == 39, "AV1 Tier 2 accepts Mesa's linear P012 output and separate tiled DPB");
    input.descriptor[68] = 4096;
    ok &= check(!stageAv1() && !usage.engines, "AV1 Tier 2 bounds the 12-bit DPB using two bytes per luma sample");
    return ok;
}

int main() {
    uint32_t packet[64] {};
    RingPackets stream(packet, 64);
    constexpr uint64_t ib = 0x12345678000;
    constexpr uint64_t fence = 0x23456789000;
    const bool built = stream.regWrite(0x2ab, 0x875) && stream.regWait(0x2af, 0x100, 0x100) &&
                       stream.indirectBuffer(8, ib, 16) && stream.fence(fence, 0x9876) && stream.end();
    const uint32_t expected[] = {
        0xb, 0xaac, 0x875, 0xc, 0xabc, 0x100, 0x100,
        2, 8, 0x45678000, 0x123, 16, 3, 0x56789000, 0x234, 0x9876, 4, 1,
    };
    bool ok = check(built && stream.size() == sizeof(expected) / sizeof(uint32_t) &&
                    std::memcmp(packet, expected, sizeof(expected)) == 0,
                    "VM update packets precede the unified IB, fence, trap, and end");

    uint32_t small[] = {0, 0, 0, 0, 0xfedcba98};
    RingPackets bounded(small, 4);
    ok &= check(!bounded.indirectBuffer(8, ib, 16) && !stream.regWrite(0x40000000, 1) &&
                !stream.indirectBuffer(7, ib, 16) && !stream.fence(fence + 1, 1) &&
                bounded.size() == 0 && small[0] == 0 && small[4] == 0xfedcba98 && stream.size() == 18,
                "invalid or oversized packets do not leave a partial command");

    constexpr uint64_t retired = 0xffffffffull;
    constexpr uint64_t emitted = 0x100000002ull;
    ok &= check(retire_fence(retired, emitted, 0) == 0x100000000ull &&
                retire_fence(retired, emitted, 2) == emitted &&
                retire_fence(emitted, emitted, 0xfffffffeu) == emitted &&
                retire_fence(retired, emitted, 3) == retired,
                "fences cross 32-bit wrap without accepting stale or unissued progress");

    uint32_t ringOffset = UINT32_MAX;
    ok &= check(reserve_fetch_block(960, 960, 1024, ringOffset) && ringOffset == 960 &&
                reserve_fetch_block(960, 1024, 1024, ringOffset) && ringOffset == 0 &&
                reserve_fetch_block(0xffffffc0, 0, 1024, ringOffset) && ringOffset == 0,
                "unified ring writes wrap at the ring boundary and across the hardware counter");
    ok &= check(!reserve_fetch_block(64, 0, 1024, ringOffset) &&
                !reserve_fetch_block(UINT32_MAX, 0, 1024, ringOffset) &&
                !reserve_fetch_block(64, 4, 1024, ringOffset),
                "ring reservation keeps one slot empty and refuses unavailable or misaligned pointers");

    uint32_t probe[64];
    std::memset(probe, 0xff, sizeof(probe));
    const uint32_t probePrefix[] = {3, 0x56789000, 0x234, 1, 4, 1};
    ok &= check(build_fence_probe(fence, 1, probe) &&
                std::memcmp(probe, probePrefix, sizeof(probePrefix)) == 0 &&
                probe[6] == 0 && probe[63] == 0 && !build_fence_probe(fence + 1, 1, probe),
                "boot probe emits a fence and trap before END and pads to the hardware fetch block");
    ok &= check(build_fence_probe(fence, 0, probe) && probe[3] == 0 &&
                retire_fence(0xffffffffull, 0x100000000ull, 0xffffffffu) == 0xffffffffull &&
                retire_fence(0xffffffffull, 0x100000000ull, probe[3]) == 0x100000000ull,
                "a reset probe uses the next fence and distinguishes wrap from the retired witness");

    uint32_t vmPrefix[40] {};
    const VcnVmRegs vmRegs {0x100, 0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107, 0x108, 0x109};
    const uint32_t vmExpected[] = {
        0xc, 0x41c, 1, 1,
        0xb, 0x400, 0x03fffc07, 0xb, 0x404, 0x56789001, 0xb, 0x408, 0x1234,
        0xb, 0x40c, 0, 0xb, 0x410, 0, 0xb, 0x414, 0xffffffff,
        0xb, 0x418, 0x0f, 0xb, 0x420, 0x00f80100, 0xc, 0x424, 0x100, 0x100,
        0xb, 0x41c, 0, 0xc, 0x404, 0xffffffff, 0x56789001,
    };
    ok &= check(build_vcn_vm_prefix(8, 0x123456789000ull, 0x03fffd07, vmRegs, vmPrefix) == sizeof(vmExpected) / sizeof(uint32_t) &&
                std::memcmp(vmPrefix, vmExpected, sizeof(vmExpected)) == 0 && vmPrefix[39] == 0 &&
                !build_vcn_vm_prefix(7, 0x123456789000ull, 0x03fffd07, vmRegs, vmPrefix) &&
                !build_vcn_vm_prefix(16, 0x123456789000ull, 0x03fffd07, vmRegs, vmPrefix) &&
                !build_vcn_vm_prefix(8, 0x123456789001ull, 0x03fffd07, vmRegs, vmPrefix) &&
                !build_vcn_vm_prefix(8, 0x1000000000000ull, 0x03fffd07, vmRegs, vmPrefix),
                "MMHUB prefix preserves fault controls, bounds the root, and brackets invalidation with the semaphore");

    uint32_t session[kProbeIbDwords], message[kProbeMessageDwords];
    const uint32_t encodeCreate[] = {
        16, 0x30000002, 0x7d6781cf, 17, 16, 0x30000001, 2, 68,
        24, 1, 1, 0x123, 0x45678000, 0, 20, 2, 28, 0, 0, 8, 0x08000001,
    };
    const auto encodeWords = build_session_probe(true, false, ib, session, message);
    ok &= check(encodeWords == 21 && std::memcmp(session, encodeCreate, sizeof(encodeCreate)) == 0 &&
                build_session_probe(true, true, ib, session, message) == 21 &&
                session[20] == 0x08000002 && session[2] == 0x7d6781d0 && session[63] == 0,
                "encode probe submits initialize and close with a fresh unified checksum");

    const uint32_t decodeHeader[] = {
        16, 0x30000002, 0x75678261, 39, 16, 0x30000001, 3, 156,
        140, 1, 1, 0x123, 0x45678000,
    };
    const uint32_t decodeCreate[] = {40, 56, 1, 0, 1, 0, 1, 40, 16, 0, 7, 0, 1920, 1088};
    const uint32_t decodeClose[14] = {40, 24, 0, 2, 1, 0};
    const auto decodeWords = build_session_probe(false, false, ib, session, message);
    ok &= check(decodeWords == 43 && std::memcmp(session, decodeHeader, sizeof(decodeHeader)) == 0 &&
                session[13] == 0 && session[42] == 0 &&
                std::memcmp(message, decodeCreate, sizeof(decodeCreate)) == 0 &&
                build_session_probe(false, true, ib, session, message) == 43 &&
                std::memcmp(message, decodeClose, sizeof(decodeClose)) == 0 &&
                !build_session_probe(false, false, ib + 4, session, message),
                "decode probe uses a page-aligned message and clears the create descriptors on close");

    ok &= check(validate_session_probe(false, true, ib, 128 * 1024, session, decodeWords, message) &&
                !validate_session_probe(false, true, ib + 4096, 128 * 1024, session, decodeWords, message),
                "decode probe fetches its descriptor only from the private scratch mapping");
    message[1] = 56;
    ok &= check(!validate_session_probe(false, true, ib, 128 * 1024, session, decodeWords, message),
                "decode close cannot declare an extra message payload");
    build_session_probe(true, false, ib, session, message);
    ok &= check(validate_session_probe(true, false, ib, 128 * 1024, session, encodeWords, message) &&
                !validate_session_probe(true, false, ib, 4096, session, encodeWords, message) &&
                !validate_session_probe(true, true, ib, 128 * 1024, session, encodeWords, message),
                "encode probe requires a full scratch mapping and its expected operation");
    build_session_probe(false, true, ib, session, message);

    ok &= check(validate_ib_frames(session, decodeWords, 1u << 3) &&
                !validate_ib_frames(session, decodeWords, 1u << 2) &&
                !validate_ib_frames(session, decodeWords - 1, 1u << 3),
                "signed decode frame respects engine availability and exact bounds");
    ++session[2];
    ok &= check(!validate_ib_frames(session, decodeWords, 1u << 3), "corrupt frame checksum is rejected");

    uint32_t commonFrames[] = {
        16, 0x30000001, 1, 36, 20, 0x33000001, 0xaaaa0000, 0, 1,
        16, 0x30000001, 1, 32, 16, 0x31000001, 0xbbbb0000, 0,
    };
    ok &= check(validate_ib_frames(commonFrames, 17, 1u << 1), "Mesa common frames can be concatenated without a signature");
    const auto writeMapped = [](void *, uint64_t address, uint32_t bytes) {
        return (address == 0xaaaa0000 && bytes == 4) || (address == 0xbbbb0000 && bytes == 8);
    };
    ok &= check(validate_common_ib(commonFrames, 17, writeMapped, nullptr), "common packets write only to mapped ranges");
    const auto readIb = [](void *context, uint64_t address, uint32_t bytes, uint32_t *dest) {
        const auto *frames = static_cast<const uint32_t *>(context);
        const uint32_t *source;
        if (address == 0x10000 && bytes == 36) source = frames;
        else if ((address == 0x10200 || address == 0x10201) && bytes == 32) source = frames + 9;
        else return false;
        std::memcpy(dest, source, bytes);
        return true;
    };
    IbRange ranges[] = {{0x10000, 36}, {0x10200, 32}};
    uint32_t staged[17] {};
    const IbMappings commonMappings {readIb, nullptr, writeMapped, nullptr, commonFrames};
    BatchUsage usage {};
    ok &= check(stage_video_ibs(ranges, 2, staged, 17, 0x2000, kValidatedUserEngines, commonMappings, usage) == 17 &&
                usage.engines == (1u << 1) && !usage.codecs &&
                std::memcmp(staged, commonFrames, sizeof(staged)) == 0,
                "multiple common IBs are staged in queue order");
    ok &= check(!stage_video_ibs(ranges, 2, staged, 16, 0x2000, kValidatedUserEngines, commonMappings, usage),
                "an IB batch that exceeds the private page is refused");
    ranges[1].address += 1;
    ok &= check(!stage_video_ibs(ranges, 2, staged, 17, 0x2000, kValidatedUserEngines, commonMappings, usage),
                "a misaligned trailing IB rejects the entire batch");
    ranges[1].address -= 1;
    commonFrames[15] += 8;
    ok &= check(!validate_common_ib(commonFrames, 17, writeMapped, nullptr), "unmapped timestamp destination is refused");
    ok &= check(!stage_video_ibs(ranges, 2, staged, 17, 0x2000, kValidatedUserEngines, commonMappings, usage),
                "a write rejected in the trailing IB rejects the entire batch");
    commonFrames[15] -= 8;
    commonFrames[14] = 0x31000007;
    ok &= check(!validate_common_ib(commonFrames, 17, writeMapped, nullptr), "unvalidated common operations are refused");
    commonFrames[13] = 12;
    ok &= check(!validate_ib_frames(commonFrames, 17, 1u << 1), "a packet cannot leave unframed trailing words");

    uint32_t mesaCreate[39] = {16, 0x30000001, 3, 156, 140, 1, 0x100001,
                               0, 0x30000, 0, 0, 0, 0, 0, 0x40000};
    uint32_t mesaMessage[] = {40, 56, 1, 0, 0x1000000, 0, 1, 40, 16, 0, 7, 0, 1920, 1088};
    const auto readDescriptor = [](void *context, uint64_t address, uint32_t bytes, uint32_t *dest) {
        if (address != 0x30000 || bytes != 56) return false;
        std::memcpy(dest, context, bytes);
        return true;
    };
    const auto contextMapped = [](void *, uint64_t address, uint32_t bytes) {
        return address == 0x40000 && bytes == 128 * 1024;
    };
    uint32_t snapshot[14] {};
    ok &= check(stage_decode_session(mesaCreate, 39, snapshot, 0x2f00, readDescriptor, contextMapped, mesaMessage) &&
                mesaCreate[8] == 0x2f00 && snapshot[4] == 0x1000000,
                "Mesa decode create is rebound to an immutable message after a full context range check");
    mesaMessage[4] = 0x2000000;
    ok &= check(snapshot[4] == 0x1000000, "descriptor mutation cannot change an already staged message");
    mesaCreate[8] = 0x30000;
    mesaCreate[14] += 256;
    ok &= check(!stage_decode_session(mesaCreate, 39, snapshot, 0x2f00, readDescriptor, contextMapped, mesaMessage),
                "decode create rejects a context without read and write access to the full range");
    mesaCreate[14] -= 256;
    mesaMessage[7] = 44;
    ok &= check(!stage_decode_session(mesaCreate, 39, snapshot, 0x2f00, readDescriptor, contextMapped, mesaMessage) &&
                mesaCreate[8] == 0x30000,
                "decode create rejects an out-of-range indexed payload before rebinding the packet");

    struct DecodeInput { const uint32_t *frame, *message; } decodeInput {mesaCreate, mesaMessage};
    const IbMappings decodeMappings {
        [](void *context, uint64_t address, uint32_t bytes, uint32_t *dest) {
            if (address != 0x10000 || bytes != 156) return false;
            std::memcpy(dest, static_cast<DecodeInput *>(context)->frame, bytes);
            return true;
        },
        [](void *context, uint64_t address, uint32_t bytes, uint32_t *dest) {
            if (address != 0x30000 || bytes != 56) return false;
            std::memcpy(dest, static_cast<DecodeInput *>(context)->message, bytes);
            return true;
        },
        nullptr, contextMapped, &decodeInput,
    };
    mesaMessage[7] = 40;
    const IbRange decodeRange {0x10000, 156};
    uint32_t sealed[1024] {};
    ok &= check(stage_video_ibs(&decodeRange, 1, sealed, 1024, 0x2000, kValidatedUserEngines, decodeMappings, usage) == 39 &&
                usage.engines == (1u << 3) && usage.codecs == RDNA4N_VIDEO_DISABLE_AVC && sealed[8] == 0x2f00 &&
                std::memcmp(sealed + 960, mesaMessage, sizeof(mesaMessage)) == 0 &&
                !stage_video_ibs(&decodeRange, 1, sealed, 127, 0x2000, 1u << 3, decodeMappings, usage),
                "validated user decode staging seals descriptors outside the submitted IB and rejects overlapping arenas");

    uint32_t combined[48];
    std::memcpy(combined, commonFrames, 36);
    std::memcpy(combined + 9, mesaCreate, sizeof(mesaCreate));
    decodeInput.frame = combined;
    auto combinedMappings = decodeMappings;
    combinedMappings.write = writeMapped;
    combinedMappings.readIb = [](void *context, uint64_t address, uint32_t bytes, uint32_t *dest) {
        if (address != 0x10000 || bytes != sizeof(combined)) return false;
        std::memcpy(dest, static_cast<DecodeInput *>(context)->frame, bytes);
        return true;
    };
    const IbRange combinedRange {0x10000, sizeof(combined)};
    const uint32_t combinedMask = (1u << 1) | (1u << 3);
    ok &= check(stage_video_ibs(&combinedRange, 1, sealed, 1024, 0x2000, combinedMask, combinedMappings, usage) == 48 &&
                usage.engines == combinedMask && sealed[17] == 0x2f00 && sealed[960 + 4] == mesaMessage[4],
                "a single IB can contain a common frame followed by a sealed decode frame");
    ok &= check(supports_batch(usage, kEncodeDisabled, RDNA4N_VIDEO_DISABLE_VP9) &&
                !supports_batch(usage, 0, RDNA4N_VIDEO_DISABLE_AVC) && !supports_batch(usage, kDecodeDisabled, 0),
                "an instance must admit the direction and all codecs in a validated batch");
    mesaMessage[7] += 4;
    ok &= check(!stage_video_ibs(&combinedRange, 1, sealed, 1024, 0x2000, combinedMask, combinedMappings, usage) &&
                !usage.engines && !usage.codecs, "a rejected descriptor does not publish partial batch usage");

    uint32_t encodeControl[] = {16, 0x30000001, 2, 68, 24, 1, 0x1000a, 0, 0x40000, 0,
                                20, 2, 28, 1, 0, 8, 0x01000006};
    const auto readEncode = [](void *context, uint64_t address, uint32_t bytes, uint32_t *dest) {
        if (address != 0x10000 || bytes != 68) return false;
        std::memcpy(dest, context, bytes);
        return true;
    };
    const IbMappings encodeMappings {readEncode, nullptr, nullptr, contextMapped, encodeControl};
    const IbRange encodeRange {0x10000, sizeof(encodeControl)};
    ok &= check(stage_video_ibs(&encodeRange, 1, sealed, 1024, 0x2000, 1u << 2, encodeMappings, usage) == 17 &&
                usage.engines == (1u << 2) && !usage.codecs &&
                !stage_video_ibs(&encodeRange, 1, sealed, 1024, 0x2000, kValidatedUserEngines, encodeMappings, usage),
                "encode control checks the firmware interface and stays gated for default user submission");
    encodeControl[8] += 256;
    ok &= check(!stage_video_ibs(&encodeRange, 1, sealed, 1024, 0x2000, 1u << 2, encodeMappings, usage),
                "encode control rejects a short session mapping");
    encodeControl[8] -= 256;
    encodeControl[16] = 0x01000003;
    ok &= check(!stage_video_ibs(&encodeRange, 1, sealed, 1024, 0x2000, 1u << 2, encodeMappings, usage),
                "encode control cannot launch an unvalidated frame");
    ok &= check(!user_submit_mask(3, 1u << 1) && !user_submit_mask(3, 1u << 3) &&
                !user_submit_mask(0, kValidatedUserEngines) &&
                user_submit_mask(1, kValidatedUserEngines) == 1 && user_submit_mask(2, 0xe) == 2,
                "user submits require common engine validation, a validated codec engine, and a live VCN instance");
    return (ok & test_decode_frame()) ? 0 : 1;
}
