#include "garnet_vcn_ring.h"
#include "garnet_vcn_control_pure.h"
#include "garnet_vcn_pstate_guard_pure.h"
#include "native_open_policy_pure.h"
#include "GarnetNativeABI.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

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
    ok &= check(!stage() && !usage.engines, "decode rejects AVC active reference count exceeding DPB array size");
    avc[468 / 4] = 1;
    // Live Safari 1080p H.264 IDR case: SPS max_num_ref_frames = 4 (codec[22] = 4, dpb[7] = 4)
    // while the IDR frame itself has curr_pic_ref_frame_num = 0 and all ref_frame_list entries = 0xff.
    auto *avcBytes = reinterpret_cast<uint8_t *>(avc);
    decode[9] = 0x7800;
    avcBytes[22] = 4;
    input.descriptor[65 + 7] = 4;
    input.descriptor[65 + 10] = 0;
    avc[464 / 4] = 0;
    avc[468 / 4] = 0;
    std::memset(avcBytes + 472, 0xff, 16);
    avc[1116 / 4] = 0;
    avc[1120 / 4] = 0;
    ok &= check(stage() == 39 && usage.engines == (1u << 3) && usage.codecs == RDNA4N_VIDEO_DISABLE_AVC,
                "decode accepts AVC IDR frame with refs=0 and dpb7=num_ref_frames=4");
    input.descriptor[65 + 10] = referenceVa;
    ok &= check(!stage() && !usage.engines, "decode rejects stray DPB VA on AVC IDR with refs=0");
    input.descriptor[65 + 10] = 0;
    avcBytes[472] = 0;
    ok &= check(!stage() && !usage.engines, "decode rejects non-0xff inactive AVC ref_frame_list entry on IDR");
    avcBytes[472] = 0xff;
    avc[1120 / 4] = 0x3u;
    ok &= check(!stage() && !usage.engines, "decode rejects stray AVC used_for_reference_flags bit on IDR");
    avc[1120 / 4] = 0;
    avc[1116 / 4] = 0x1u;
    ok &= check(!stage() && !usage.engines, "decode rejects stray AVC non_existing_frame_flags bit on IDR");
    avc[1116 / 4] = 0;
    input.descriptor[65 + 7] = 3;
    ok &= check(!stage() && !usage.engines, "decode rejects AVC dpb7 disagreeing with SPS num_ref_frames");
    input.descriptor[65 + 7] = 4;
    // P-frame warming up a 4-ref DPB: 1 active reference (slot 0), slots 1..3 inactive (0xff + VA 0).
    avc[464 / 4] = 1;
    avc[468 / 4] = 1;
    avcBytes[472] = 0;
    avc[1120 / 4] = 0x3u;
    input.descriptor[65 + 10] = referenceVa;
    ok &= check(stage() == 39 && usage.engines == (1u << 3) && usage.codecs == RDNA4N_VIDEO_DISABLE_AVC,
                "decode accepts AVC P-frame warming up DPB with refs=1 and dpb7=num_ref_frames=4");
    input.descriptor[65 + 11] = referenceVa;
    ok &= check(!stage() && !usage.engines, "decode rejects stray VA in inactive AVC DPB slot >= refs");
    input.descriptor[65 + 11] = 0;
    avcBytes[473] = 2;
    ok &= check(!stage() && !usage.engines, "decode rejects non-0xff inactive AVC ref_frame_list entry >= refs");
    avcBytes[473] = 0xff;
    avc[1120 / 4] = 0x7u;
    ok &= check(!stage() && !usage.engines, "decode rejects stray AVC used_for_reference_flags bit >= 2*refs");
    avc[1120 / 4] = 0;
    // Intra-only AVC stream: num_ref_frames = 0, dpb7 = 0, refs = 0.
    avcBytes[22] = 0;
    input.descriptor[65 + 7] = 0;
    input.descriptor[65 + 10] = 0;
    avc[464 / 4] = 0;
    avc[468 / 4] = 0;
    std::memset(avcBytes + 472, 0xff, 16);
    ok &= check(stage() == 39 && usage.engines == (1u << 3) && usage.codecs == RDNA4N_VIDEO_DISABLE_AVC,
                "decode accepts intra-only AVC frame with num_ref_frames=0 and dpb7=0");
    // Restore baseline 1-ref AVC fixture before continuing.
    decode[9] = 0x3000;
    avcBytes[22] = 1;
    input.descriptor[65 + 7] = 1;
    input.descriptor[65 + 10] = referenceVa;
    avc[468 / 4] = 1;
    avc[472 / 4] = 0xffffff00u;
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
    hevc[204] = 0xff;
    hevc[12] = 15;
    input.descriptor[65 + 7] = 15;
    input.descriptor[65 + 10] = 0;
    hevc[124] = 0x7f;
    decode[9] = 0xc7ff;
    ok &= check(!stage() && !usage.engines, "HEVC 16-slot DPB still enforces 16 context slots when dpb7 clamps to 15");
    decode[9] = 0xc800;
    ok &= check(stage() == 39 && usage.engines == (1u << 3) && usage.codecs == RDNA4N_VIDEO_DISABLE_HEVC,
                "HEVC accepts sps_max_dec_pic_buffering_minus1=15 with Mesa-clamped dpb7=15");
    hevc[12] = 16;
    ok &= check(!stage() && !usage.engines, "HEVC rejects sps_max_dec_pic_buffering_minus1 > 15");
    hevc[12] = 0;
    input.descriptor[65 + 7] = 1;
    decode[9] = 0x9000;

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
    uint32_t vp9ProbWords[kVp9TableWords] {};
    constexpr uint64_t vp9ProbVa = 0xf000;
    Vp9ProbStaging vp9Prob {vp9ProbWords, vp9ProbVa, false};
    auto stageVp9 = [&] { return stage_video_ibs(&range, 1, sealed, 2048, 0x2000, 1u << 3, mappings, usage, nullptr, &vp9Prob); };
    ok &= check(!stage_video_ibs(&range, 1, sealed, 2048, 0x2000, 1u << 3, mappings, usage) && !usage.engines,
                "VP9 decode refuses staging without a writable probability table page");
    const auto vp9Staged = stageVp9();
    ok &= check(vp9Staged == 39 && usage.engines == (1u << 3) && usage.codecs == RDNA4N_VIDEO_DISABLE_VP9 &&
                    vp9Prob.used && sealed[8] == 0x3d00 && sealed[24] == vp9ProbVa &&
                    vp9ProbWords[0] == 0xaabbccdd,
                "VP9 decode keeps the message in the RO arena and stages PROB_TBL_BUFFER in the writable page");
    const IbRange twoVp9[2] {range, range};
    ok &= check(!stage_video_ibs(twoVp9, 2, sealed, 2048, 0x2000, 1u << 3, mappings, usage, nullptr, &vp9Prob) &&
                    !usage.engines && !vp9Prob.used,
                "VP9 decode rejects two VP9 frames in one batch that would alias the single writable prob page");
    avc[0] |= 0x80u;
    reinterpret_cast<uint8_t *>(input.scaling)[2304 + 42] = 2;
    ok &= check(!stageVp9() && !usage.engines && !vp9Prob.used,
                "VP9 decode rejects an invalid segmentation abs_delta in PROB_TBL_BUFFER");
    reinterpret_cast<uint8_t *>(input.scaling)[2304 + 42] = 0;
    avc[0] &= ~0x80u;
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

static bool test_vcn_control_and_prefix_switches() {
    bool ok = true;

    // 1. ABI bit constants & action 116 routing
    ok &= check(RDNA4N_INFO_VT_ENABLED == (1u << 12) && RDNA4N_INFO_VT_DENIED == (1u << 13),
                "ABI VT enable/denied flags match locked bit positions");
    ok &= check(rdna4native::policy::vcn_control_is_action(116u) &&
                !rdna4native::policy::vcn_control_is_action(115u) &&
                !rdna4native::policy::vcn_control_is_action(117u),
                "action 116 predicate admits only kActVcnControl");

    // 2. Action 116 arg pack/decode/validation
    ok &= check(garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_STATUS, 0)) &&
                !garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_STATUS, 1)),
                "action 116 STATUS requires zero payload");
    for (uint64_t m = 0; m <= 3; ++m) {
        const uint64_t arg = garnet_vcnctl_pack(GARNET_VCNCTL_PREFIX, m);
        ok &= check(garnet_vcnctl_arg_ok(arg) && garnet_vcnctl_subcmd(arg) == GARNET_VCNCTL_PREFIX &&
                    garnet_vcnctl_val(arg) == m, "action 116 PREFIX accepts 0..3");
    }
    ok &= check(!garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_PREFIX, 4)),
                "action 116 PREFIX rejects >= 4");
    ok &= check(garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_WORKLOAD, 0)) &&
                garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_WORKLOAD, 1)) &&
                !garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_WORKLOAD, 2)),
                "action 116 WORKLOAD validates 0/1");
    ok &= check(garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VT_ENABLE, 1)) &&
                !garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VT_ENABLE, 2)) &&
                garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VT_XPC_MMAP, 1)) &&
                !garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VT_XPC_MMAP, 2)) &&
                garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VCN_PROBE, 1)) &&
                !garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VCN_PROBE, 2)) &&
                garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_APP_SEL_STATS, 1)) &&
                !garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_APP_SEL_STATS, 2)),
                "action 116 boolean switches validate 0/1");
    ok &= check(!garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VT_DENY_ADD, 0)) &&
                garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VT_DENY_ADD, 0x1234)) &&
                !garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VT_DENY_REM, 0)) &&
                garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VT_DENY_CLEAR, 0)) &&
                !garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VT_DENY_CLEAR, 1)) &&
                garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VT_DENY_LIST, 7)) &&
                !garnet_vcnctl_arg_ok(garnet_vcnctl_pack(GARNET_VCNCTL_VT_DENY_LIST, 8)) &&
                !garnet_vcnctl_arg_ok(garnet_vcnctl_pack(11u, 0)),
                "action 116 VT denylist subcommands and unknown subcommand validation");

    // 3. Dedicated MMHUB engines vs legacy Eng17 and trimmed 24-dw prefix
    ok &= check(garnet_vcn_prefix_engine(GARNET_VCN_PREFIX_LEGACY39_ENG17, 0, 17) == 17 &&
                garnet_vcn_prefix_engine(GARNET_VCN_PREFIX_LEGACY39_ENG17, 1, 17) == 17 &&
                garnet_vcn_prefix_engine(GARNET_VCN_PREFIX_TRIM24_ENG17, 0, 17) == 17 &&
                garnet_vcn_prefix_engine(GARNET_VCN_PREFIX_TRIM24_ENG17, 1, 17) == 17 &&
                garnet_vcn_prefix_engine(GARNET_VCN_PREFIX_TRIM24_ENG01, 0, 17) == 0 &&
                garnet_vcn_prefix_engine(GARNET_VCN_PREFIX_TRIM24_ENG01, 1, 17) == 1 &&
                garnet_vcn_prefix_engine(GARNET_VCN_PREFIX_ZERO_CLEAN, 0, 17) == 0 &&
                garnet_vcn_prefix_engine(GARNET_VCN_PREFIX_ZERO_CLEAN, 1, 17) == 1,
                "S_prefix maps Eng17 for modes 0/1 and dedicated Eng0/Eng1 for modes 2/3");

    const VcnVmRegs regs {0x1010, 0x1020, 0x1021, 0x1030, 0x1031, 0x1040, 0x1041, 0x1050, 0x1051, 0x1052};
    uint32_t fullPrefix[40] {};
    uint32_t trimPrefix[40] {};
    const size_t fullWords = build_vcn_vm_prefix(9, 0x8001234000ull, 0x55aau, regs, fullPrefix);
    const size_t trimWords = build_vcn_vm_prefix_trimmed(9, 0x8001234000ull, regs, trimPrefix);
    ok &= check(fullWords == 39 && trimWords == 24,
                "full prefix is 39 dwords and trimmed prefix is exactly 24 dwords");
    bool trimmedHasForbiddenReg = false;
    for (size_t i = 0; i < trimWords; ++i) {
        const uint32_t w = trimPrefix[i];
        if (w == regs.contextControl * 4u || w == regs.startLo * 4u || w == regs.startHi * 4u ||
            w == regs.endLo * 4u || w == regs.endHi * 4u) {
            trimmedHasForbiddenReg = true;
        }
    }
    ok &= check(!trimmedHasForbiddenReg &&
                trimPrefix[1] == regs.invalidateSemaphore * 4u &&
                trimPrefix[5] == regs.baseLo * 4u && trimPrefix[8] == regs.baseHi * 4u &&
                trimPrefix[11] == regs.invalidateRequest * 4u && trimPrefix[14] == regs.invalidateAck * 4u &&
                trimPrefix[15] == (1u << 9) && trimPrefix[16] == (1u << 9) &&
                trimPrefix[18] == regs.invalidateSemaphore * 4u && trimPrefix[19] == 0u &&
                trimPrefix[21] == regs.baseLo * 4u,
                "trimmed 24-dw prefix omits CNTL/START/END and keeps SEM/BASE/REQ/ACK");
    ok &= check(build_vcn_vm_prefix_trimmed(0, 0x8001234000ull, regs, trimPrefix) == 0 &&
                build_vcn_vm_prefix_trimmed(16, 0x8001234000ull, regs, trimPrefix) == 0 &&
                build_vcn_vm_prefix_trimmed(9, 0x8001234001ull, regs, trimPrefix) == 0,
                "trimmed 24-dw prefix rejects invalid VMID or misaligned root");

    // 4. Prefix plan across S_prefix 0..3 + fail-closed CNTL guard
    const auto p0Clean = garnet_vcn_make_prefix_plan(GARNET_VCN_PREFIX_LEGACY39_ENG17, 0, 17, 0, 0, 1);
    ok &= check(p0Clean.engine == 17 && p0Clean.prefix_kind == GARNET_VCN_PREFIX_KIND_FULL39 &&
                p0Clean.write_host_cntl == 1 && p0Clean.write_host_bounds == 0 && p0Clean.cntl_repaired == 0,
                "S_prefix=0 steady-state emits 39-dw on Eng17 and writes host CNTL");
    const auto p1Clean = garnet_vcn_make_prefix_plan(GARNET_VCN_PREFIX_TRIM24_ENG17, 0, 17, 0, 0, 1);
    ok &= check(p1Clean.engine == 17 && p1Clean.prefix_kind == GARNET_VCN_PREFIX_KIND_TRIM24 &&
                p1Clean.write_host_cntl == 0 && p1Clean.write_host_bounds == 0 && p1Clean.cntl_repaired == 0,
                "S_prefix=1 steady-state emits 24-dw on Eng17 without host CNTL/bounds writes");
    const auto p2Rebind = garnet_vcn_make_prefix_plan(GARNET_VCN_PREFIX_TRIM24_ENG01, 1, 17, 1, 1, 1);
    ok &= check(p2Rebind.engine == 1 && p2Rebind.prefix_kind == GARNET_VCN_PREFIX_KIND_TRIM24 &&
                p2Rebind.write_host_cntl == 1 && p2Rebind.write_host_bounds == 1 && p2Rebind.cntl_repaired == 0,
                "S_prefix=2 rebind on VCN1 uses Eng1, writes host CNTL + START/END, and emits 24-dw");
    const auto p3Clean = garnet_vcn_make_prefix_plan(GARNET_VCN_PREFIX_ZERO_CLEAN, 0, 17, 0, 0, 1);
    ok &= check(p3Clean.engine == 0 && p3Clean.prefix_kind == GARNET_VCN_PREFIX_KIND_NONE0 &&
                p3Clean.write_host_cntl == 0 && p3Clean.write_host_bounds == 0 && p3Clean.cntl_repaired == 0,
                "S_prefix=3 clean steady-state emits 0-dw prefix when CNTL is enabled");
    const auto p3Flush = garnet_vcn_make_prefix_plan(GARNET_VCN_PREFIX_ZERO_CLEAN, 0, 17, 0, 1, 1);
    ok &= check(p3Flush.engine == 0 && p3Flush.prefix_kind == GARNET_VCN_PREFIX_KIND_TRIM24 &&
                p3Flush.write_host_cntl == 0 && p3Flush.write_host_bounds == 0 && p3Flush.cntl_repaired == 0,
                "S_prefix=3 flush-needed frame emits 24-dw prefix on Eng0");
    const auto p3Repair = garnet_vcn_make_prefix_plan(GARNET_VCN_PREFIX_ZERO_CLEAN, 0, 17, 0, 0, 0);
    ok &= check(p3Repair.engine == 0 && p3Repair.prefix_kind == GARNET_VCN_PREFIX_KIND_TRIM24 &&
                p3Repair.write_host_cntl == 1 && p3Repair.write_host_bounds == 1 && p3Repair.cntl_repaired == 1,
                "S_prefix=3 fail-closed CNTL guard forces CNTL+bounds repair and 24-dw flush when ENABLE==0");

    // 5. Partial-page arena copy spans (low IB + high sealed descriptors)
    constexpr uint32_t kPageSz = 4096u;
    constexpr uint32_t kArenaSz = 13u * kPageSz;
    const auto sp0 = garnet_vcn_arena_page_spans(0, kPageSz, 192, kArenaSz - 2048, kArenaSz);
    const auto sp5 = garnet_vcn_arena_page_spans(5, kPageSz, 192, kArenaSz - 2048, kArenaSz);
    const auto sp12 = garnet_vcn_arena_page_spans(12, kPageSz, 192, kArenaSz - 2048, kArenaSz);
    ok &= check(sp0.count == 1 && sp0.off[0] == 0 && sp0.len[0] == 192 &&
                sp5.count == 0 &&
                sp12.count == 1 && sp12.off[0] == 2048 && sp12.len[0] == 2048,
                "partial-page arena copy touches only low IB and high descriptor tail pages");
    const auto spBoth = garnet_vcn_arena_page_spans(0, kPageSz, 256, 3072, kPageSz);
    const auto spMerge = garnet_vcn_arena_page_spans(0, kPageSz, 2500, 2000, kPageSz);
    ok &= check(spBoth.count == 2 && spBoth.off[0] == 0 && spBoth.len[0] == 256 &&
                spBoth.off[1] == 3072 && spBoth.len[1] == 1024 &&
                spMerge.count == 1 && spMerge.off[0] == 0 && spMerge.len[0] == kPageSz,
                "single-page dual spans emit two slices when disjoint and coalesce when overlapping");

    // 6. S_workload desired-state idempotent transitions & S3 resume
    garnet_vcn_workload_state_t wl {};
    garnet_vcn_workload_init(&wl);
    uint32_t want = 0;
    ok &= check(!garnet_vcn_workload_next(&wl, 0, 1, 0, &want) && want == GARNET_SMU_WORKLOAD_DEFAULT,
                "S_workload=0 never requests SMU video mask");
    ok &= check(!garnet_vcn_workload_next(&wl, 1, 0, 0, &want) && want == GARNET_SMU_WORKLOAD_DEFAULT,
                "S_workload=1 with VCN idle stays at default mask");
    ok &= check(garnet_vcn_workload_next(&wl, 1, 1, 0, &want) && want == GARNET_SMU_WORKLOAD_VIDEO,
                "S_workload=1 with VCN active requests 0x09 video mask");
    // Failure (commit with ok=0) stays dirty for retry
    garnet_vcn_workload_commit(&wl, want, 0);
    ok &= check(garnet_vcn_workload_next(&wl, 1, 1, 0, &want) && want == GARNET_SMU_WORKLOAD_VIDEO,
                "failed SMU SetWorkloadMask stays dirty without losing desired state");
    garnet_vcn_workload_commit(&wl, want, 1);
    ok &= check(!garnet_vcn_workload_next(&wl, 1, 1, 0, &want),
                "applied 0x09 mask is idempotent while VCN stays active");
    ok &= check(garnet_vcn_workload_next(&wl, 1, 0, 0, &want) && want == GARNET_SMU_WORKLOAD_DEFAULT,
                "VCN power-down restores 0x01 default mask");
    garnet_vcn_workload_commit(&wl, want, 1);
    ok &= check(!garnet_vcn_workload_next(&wl, 1, 0, 0, &want),
                "restored 0x01 mask is idempotent");
    garnet_vcn_workload_commit(&wl, GARNET_SMU_WORKLOAD_VIDEO, 1);
    garnet_vcn_workload_on_resume(&wl, 1);
    ok &= check(garnet_vcn_workload_next(&wl, 1, 1, 0, &want) && want == GARNET_SMU_WORKLOAD_VIDEO,
                "S3 resume marks dirty so active VCN re-asserts 0x09");
    ok &= check(garnet_vcn_workload_desired(1, 1, 1) == GARNET_SMU_WORKLOAD_DEFAULT,
                "suspended VCN forces default workload mask");

    // 7. MMHUB READREGS diagnostic allowlist (NEVER allows ENGn_SEM)
    constexpr uint64_t mmBase = 0x1a000ull;
    constexpr uint32_t kEng0Sem = 0x0575u, kEng0Req = 0x0587u, kEng0Ack = 0x0599u, kEngDist = 1u;
    ok &= check(garnet_mmhub_diag_regs_allowed(mmBase, kEng0Sem, kEng0Req, kEng0Ack, kEngDist, mmBase + kEng0Req, 1) &&
                garnet_mmhub_diag_regs_allowed(mmBase, kEng0Sem, kEng0Req, kEng0Ack, kEngDist, mmBase + kEng0Ack, 1) &&
                garnet_mmhub_diag_regs_allowed(mmBase, kEng0Sem, kEng0Req, kEng0Ack, kEngDist, mmBase + kEng0Req + 1u, 1) &&
                garnet_mmhub_diag_regs_allowed(mmBase, kEng0Sem, kEng0Req, kEng0Ack, kEngDist, mmBase + kEng0Ack + 1u, 1) &&
                garnet_mmhub_diag_regs_allowed(mmBase, kEng0Sem, kEng0Req, kEng0Ack, kEngDist, mmBase + kEng0Req + 17u, 1) &&
                garnet_mmhub_diag_regs_allowed(mmBase, kEng0Sem, kEng0Req, kEng0Ack, kEngDist, mmBase + kEng0Ack + 17u, 1) &&
                garnet_mmhub_diag_regs_allowed(mmBase, kEng0Sem, kEng0Req, kEng0Ack, kEngDist, mmBase + GARNET_MMHUB_FAULT_STATUS_LO, 4),
                "MMHUB diagnostic allowlist admits ENG0/1/17 REQ/ACK and L2 fault status/addr");
    bool semRejected = true;
    for (uint32_t e = 0; e <= 17u; ++e) {
        semRejected &= !garnet_mmhub_diag_regs_allowed(mmBase, kEng0Sem, kEng0Req, kEng0Ack, kEngDist,
                                                       mmBase + kEng0Sem + e, 1);
    }
    ok &= check(semRejected &&
                !garnet_mmhub_diag_regs_allowed(mmBase, kEng0Sem, kEng0Req, kEng0Ack, kEngDist, mmBase + kEng0Sem + 17u, 2) &&
                !garnet_mmhub_diag_regs_allowed(mmBase, kEng0Sem, kEng0Req, kEng0Ack, kEngDist, mmBase + kEng0Req + 2u, 1),
                "MMHUB diagnostic allowlist unconditionally refuses all ENGn_SEM and other engines");

    // 8. Synthetic probe latency summary
    const uint32_t lats[10] = {500, 120, 25000, 300, 180, 400, 21000, 250, 350, 200};
    const auto sum = garnet_vcn_probe_summarize(lats, 10);
    // sorted: [120, 180, 200, 250, 300, 350, 400, 500, 21000, 25000]; idx(p50)=(9/2)=4->300, idx(p95)=(9*95/100)=8->21000
    ok &= check(sum.count == 10 && sum.p50_us == 300 && sum.p95_us == 21000 &&
                sum.max_us == 25000 && sum.stalls_over_20ms == 2,
                "synthetic probe summarizes p50/p95/max and >20ms stalls accurately");

    // 9. Kernel VT denylist table & WindowServer always-denied invariant
    uint64_t denySlots[GARNET_VT_DENY_MAX] {};
    const uint64_t kVt1 = garnet_vt_proc_key("VTDecoderXPCService");
    const uint64_t kVt2 = garnet_vt_proc_key("VTDecoderXPCService2");
    ok &= check(kVt1 != 0 && kVt2 != 0 && kVt1 != kVt2 && (kVt1 >> 56) == 0,
                "VT process key distinguishes >16-char names and fits in 56 bits");
    ok &= check(amdgpu::vcnctl::vt_proc_is_denied(denySlots, "WindowServer", false) &&
                amdgpu::vcnctl::vt_proc_is_denied(denySlots, "any", true) &&
                !amdgpu::vcnctl::vt_proc_is_denied(denySlots, "VTDecoderXPCService", false),
                "WindowServer is always VT-denied even with empty denylist");
    ok &= check(amdgpu::vcnctl::vt_deny_add(denySlots, kVt1) == amdgpu::vcnctl::kDenyOk &&
                amdgpu::vcnctl::vt_deny_add(denySlots, kVt1) == amdgpu::vcnctl::kDenyExists &&
                amdgpu::vcnctl::vt_proc_is_denied(denySlots, "VTDecoderXPCService", false) &&
                !amdgpu::vcnctl::vt_proc_is_denied(denySlots, "VTDecoderXPCService2", false) &&
                amdgpu::vcnctl::vt_deny_count(denySlots) == 1,
                "VT denylist adds, deduplicates, and matches exact process key");
    ok &= check(amdgpu::vcnctl::vt_deny_remove(denySlots, kVt1) == amdgpu::vcnctl::kDenyOk &&
                amdgpu::vcnctl::vt_deny_remove(denySlots, kVt1) == amdgpu::vcnctl::kDenyNotFound &&
                !amdgpu::vcnctl::vt_proc_is_denied(denySlots, "VTDecoderXPCService", false) &&
                amdgpu::vcnctl::vt_deny_count(denySlots) == 0,
                "VT denylist removes cleanly");
    bool filled = true;
    for (uint32_t i = 0; i < GARNET_VT_DENY_MAX; ++i)
        filled &= amdgpu::vcnctl::vt_deny_add(denySlots, 0x100ull + i) == amdgpu::vcnctl::kDenyOk;
    ok &= check(filled &&
                amdgpu::vcnctl::vt_deny_add(denySlots, 0x9999ull) == amdgpu::vcnctl::kDenyFull &&
                amdgpu::vcnctl::vt_deny_clear(denySlots) == amdgpu::vcnctl::kDenyOk &&
                amdgpu::vcnctl::vt_deny_count(denySlots) == 0,
                "VT denylist enforces 64-entry cap and clears cleanly");

    // 10. VT boot-arg default (ON by default; garnet-vt=0 kill-switch disables)
    ok &= check(garnet_vt_boot_default(0, 0u) == 1u &&
                garnet_vt_boot_default(0, 1u) == 1u &&
                garnet_vt_boot_default(1, 1u) == 1u &&
                garnet_vt_boot_default(1, 2u) == 1u &&
                garnet_vt_boot_default(1, 0u) == 0u,
                "VT routing defaults ON and honors garnet-vt=0 kill-switch");

    // 11. VCN 5.0 DF C-state allow (0x3B) + DCLK0 soft-min floor state machine
    garnet_vcn_perf_hint_state_t ph {};
    garnet_vcn_perf_hint_init(&ph);
    auto phAct = garnet_vcn_perf_hint_plan(&ph, 0, 0, 0);
    ok &= check(!phAct.send_df_cstate && !phAct.send_dclk0_min &&
                phAct.df_cstate_allow == 1u && phAct.dclk0_min_mhz == 0u,
                "VCN perf hints idle on init emit no SMU traffic");
    ok &= check(garnet_vcn_perf_hint_active_dclk_mhz(0u) == GARNET_VCN_DCLK0_FALLBACK_MHZ &&
                garnet_vcn_perf_hint_active_dclk_mhz(1600u) == 1600u &&
                garnet_vcn_perf_hint_active_dclk_mhz(2600u) == GARNET_VCN_DCLK0_MAX_CAP_MHZ &&
                garnet_vcn_perf_hint_active_vclk_mhz(0u) == GARNET_VCN_VCLK0_FALLBACK_MHZ &&
                garnet_vcn_perf_hint_active_vclk_mhz(1900u) == 1900u &&
                garnet_vcn_perf_hint_active_vclk_mhz(3000u) == GARNET_VCN_VCLK0_MAX_CAP_MHZ,
                "VCN active DCLK0/VCLK0 floors use queried DPM max capped cleanly with fallback");
    ph.queried_dclk0_mhz = 1600u;
    ph.queried_vclk0_mhz = 1900u;
    phAct = garnet_vcn_perf_hint_plan(&ph, 1, 0, 0);
    ok &= check(phAct.send_df_cstate == 1u && phAct.df_cstate_allow == 0u &&
                phAct.send_dclk0_min == 1u && phAct.dclk0_min_mhz == 1600u &&
                phAct.send_vclk0_min == 1u && phAct.vclk0_min_mhz == 1900u,
                "VCN power-up disallows DF C-state (0x3B=0) and raises DCLK0/VCLK0 soft-min");
    // Failed power-up send stays dirty & conservatively marks disallowed so teardown still restores 1
    garnet_vcn_perf_hint_commit_v2(&ph, phAct, 0, 1, 1);
    ok &= check(ph.df_cstate_disallowed == 1u && ph.dirty == 1u &&
                ph.applied_dclk0_mhz == 1600u && ph.applied_vclk0_mhz == 1900u,
                "failed DF C-state disallow conservatively tracks active so teardown restores allow=1");
    phAct = garnet_vcn_perf_hint_plan(&ph, 1, 0, 0);
    ok &= check(phAct.send_df_cstate == 1u && phAct.df_cstate_allow == 0u,
                "dirty DF C-state retries while VCN remains active");
    garnet_vcn_perf_hint_commit_v2(&ph, phAct, 1, 1, 1);
    phAct = garnet_vcn_perf_hint_plan(&ph, 1, 0, 0);
    ok &= check(!phAct.send_df_cstate && !phAct.send_dclk0_min && !phAct.send_vclk0_min,
                "applied VCN perf hints are idempotent while instances stay active");
    // Power-down restores DF C-state allow=1 and releases DCLK0/VCLK0 soft-min=0
    phAct = garnet_vcn_perf_hint_plan(&ph, 0, 0, 0);
    ok &= check(phAct.send_df_cstate == 1u && phAct.df_cstate_allow == 1u &&
                phAct.send_dclk0_min == 1u && phAct.dclk0_min_mhz == 0u &&
                phAct.send_vclk0_min == 1u && phAct.vclk0_min_mhz == 0u,
                "VCN power-down restores DF C-state allow=1 and releases DCLK0/VCLK0 soft-min");
    garnet_vcn_perf_hint_commit_v2(&ph, phAct, 1, 1, 1);
    phAct = garnet_vcn_perf_hint_plan(&ph, 0, 0, 0);
    ok &= check(!phAct.send_df_cstate && !phAct.send_dclk0_min && !phAct.send_vclk0_min &&
                ph.df_cstate_disallowed == 0u && ph.applied_dclk0_mhz == 0u && ph.applied_vclk0_mhz == 0u,
                "restored VCN perf hints are idempotent while idle");
    // Unconditional teardown/error restore ALWAYS sends 0x3B(1) + DCLK0(0) + VCLK0(0)
    phAct = garnet_vcn_perf_hint_plan(&ph, 1, 0, 1);
    ok &= check(phAct.send_df_cstate == 1u && phAct.df_cstate_allow == 1u &&
                phAct.send_dclk0_min == 1u && phAct.dclk0_min_mhz == 0u &&
                phAct.send_vclk0_min == 1u && phAct.vclk0_min_mhz == 0u,
                "teardown/error forceRestore unconditionally restores DF C-state allow=1 and DCLK0/VCLK0=0");
    // Suspended VCN forces restore even when powerUnconfirmed is still set
    garnet_vcn_perf_hint_commit_v2(&ph, garnet_vcn_perf_hint_plan(&ph, 1, 0, 0), 1, 1, 1);
    phAct = garnet_vcn_perf_hint_plan(&ph, 1, 1, 0);
    ok &= check(phAct.send_df_cstate == 1u && phAct.df_cstate_allow == 1u &&
                phAct.send_dclk0_min == 1u && phAct.dclk0_min_mhz == 0u &&
                phAct.send_vclk0_min == 1u && phAct.vclk0_min_mhz == 0u,
                "suspended VCN forces DF C-state allow=1 and DCLK0/VCLK0=0");
    // S3 resume invalidates cached DCLK0/VCLK0 queries and marks dirty when previously active
    garnet_vcn_perf_hint_on_resume(&ph);
    ok &= check(ph.queried_dclk0_mhz == 0u && ph.queried_vclk0_mhz == 0u && ph.dirty == 1u,
                "S3 resume resets cached DCLK0/VCLK0 DPM queries and marks perf hints dirty");

    return ok;
}

static bool test_encode_frame() {
    constexpr uint64_t sessionVa = 0x40000;
    constexpr uint64_t inLumaVa = 0x100000, inChromaVa = 0x120000;
    constexpr uint64_t dpbLuma0 = 0x200000, dpbLuma1 = 0x300000;
    constexpr uint64_t bsVa = 0x400000, fbVa = 0x480000, statsVa = 0x490000;
    constexpr uint64_t av1SdbVa = 0x500000, av1CdfVa = 0x600000;

    struct State {
        uint32_t ib[2048] {};
        uint32_t ibBytes = 0;
        bool allowRead = true, allowWrite = true, allowRw = true;
        bool allowCdf = true, allowSdb = true;
    } st;

    const auto appendPkt = [&](uint32_t op, const uint32_t *payload, size_t n, size_t &pos) {
        st.ib[pos++] = static_cast<uint32_t>((n + 2) * sizeof(uint32_t));
        st.ib[pos++] = op;
        for (size_t i = 0; i < n; ++i) st.ib[pos++] = payload[i];
    };
    const auto fillDpbSlot = [](uint32_t *s, uint64_t luma, uint32_t pitch, uint64_t chroma, uint64_t fcb) {
        s[0] = static_cast<uint32_t>(luma >> 32); s[1] = static_cast<uint32_t>(luma);
        s[2] = pitch;
        s[3] = static_cast<uint32_t>(chroma >> 32); s[4] = static_cast<uint32_t>(chroma);
        s[5] = pitch / 2;
        s[6] = s[7] = s[8] = 0;
        s[9] = 1; // RENCODE_REC_SWIZZLE_MODE_256B_D_GFX12
        s[10] = static_cast<uint32_t>(fcb >> 32); s[11] = static_cast<uint32_t>(fcb);
        s[12] = 1024;
        s[13] = 1024 + 22528;
        s[14] = 0;
    };

    const auto buildFrame = [&](uint32_t standard, bool rgbIn, bool tenBitOut, bool withStats) {
        std::memset(st.ib, 0, sizeof(st.ib));
        size_t pos = 0;
        // Frame header
        st.ib[pos++] = 16; st.ib[pos++] = 0x30000001; st.ib[pos++] = 2; st.ib[pos++] = 0;
        // session_info
        const uint32_t si[] = {0x1000a, static_cast<uint32_t>(sessionVa >> 32), static_cast<uint32_t>(sessionVa), 0};
        appendPkt(0x01, si, 4, pos);
        // task_info (feedback = 1)
        const size_t taskSizeIdx = pos + 2;
        const uint32_t ti[] = {0, 1, 1};
        appendPkt(0x02, ti, 3, pos);
        // session_init (256x128)
        const uint32_t sinit[10] = {standard, 256, 128, 0, 0, 0, 0, 0, 0, 0};
        appendPkt(0x03, sinit, 10, pos);
        if (standard == 1) { // H.264
            const uint32_t sc[] = {0, 128};
            appendPkt(0x00200001, sc, 2, pos);
            const uint32_t sm[] = {0, 1, 0, 1, 1, 1, 100, 40, 1, 0};
            appendPkt(0x00200002, sm, 10, pos);
            const uint32_t db[] = {0, 0, 0, 0, 0};
            appendPkt(0x00200004, db, 5, pos);
            uint32_t sh[48] {};
            sh[16] = 1; sh[17] = 8; // COPY 8 bits
            sh[18] = 0x00020000;    // FIRST_MB
            sh[20] = 0;             // END
            appendPkt(0x0000000b, sh, 48, pos);
        } else if (standard == 0) { // HEVC
            const uint32_t sc[] = {0, 8, 8};
            appendPkt(0x00100001, sc, 3, pos);
            const uint32_t sm[] = {0, 1, 1, 0, 0, 1, 1, 1, 0, 1};
            appendPkt(0x00100002, sm, 10, pos);
            const uint32_t db[] = {1, 0, 0, 0, 0, 0, 1};
            appendPkt(0x00100003, db, 7, pos);
            uint32_t sh[48] {};
            sh[16] = 1; sh[17] = 16;
            sh[18] = 0x00010001; // FIRST_SLICE
            sh[20] = 0;
            appendPkt(0x0000000b, sh, 48, pos);
        } else { // AV1
            uint32_t sm[48] {};
            sm[1] = 0x10;
            appendPkt(0x00300001, sm, 48, pos);
            uint32_t tc[88] {};
            tc[0] = 1; tc[1] = 1; tc[2] = 4; tc[4] = 2; tc[20] = 1; tc[85] = 2; tc[86] = 0; tc[87] = 3;
            appendPkt(0x00300002, tc, 88, pos);
            const uint32_t bsInst[] = {
                12, 2, 1,               // OBU_START(FRAME)
                16, 1, 16, 0x32000000,  // COPY 16 bits
                8, 3,                   // OBU_SIZE
                8, 10,                  // V5 BASE_Q_IDX
                8, 14,                  // TILE_GROUP_OBU
                8, 4,                   // OBU_END
                8, 0,                   // END
            };
            appendPkt(0x00300003, bsInst, sizeof(bsInst) / sizeof(uint32_t), pos);
        }
        // enc_params
        const uint32_t ep[10] = {
            1, 65536,
            static_cast<uint32_t>(inLumaVa >> 32), static_cast<uint32_t>(inLumaVa),
            rgbIn ? 0u : static_cast<uint32_t>(inChromaVa >> 32), rgbIn ? 0u : static_cast<uint32_t>(inChromaVa),
            256, rgbIn ? 0u : 128u, 2, 1,
        };
        appendPkt(0x0000000f, ep, 10, pos);
        if (standard == 1) {
            uint32_t hp[75] {};
            hp[2] = 1; hp[5] = 0; hp[37] = 1; hp[38] = UINT32_MAX; hp[73] = 1;
            appendPkt(0x00200003, hp, 75, pos);
        } else if (standard == 0) {
            uint32_t hp[17] {};
            hp[0] = 0; hp[15] = 1;
            appendPkt(0x00100004, hp, 17, pos);
        } else {
            uint32_t ap[10] = {0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 0, UINT32_MAX, 1};
            appendPkt(0x00300004, ap, 10, pos);
            const uint32_t cdf[] = {1, static_cast<uint32_t>(av1CdfVa >> 32), static_cast<uint32_t>(av1CdfVa)};
            appendPkt(0x00000019, cdf, 3, pos);
        }
        // ctx2 (1029 payload dwords)
        uint32_t ctx[1029] {};
        if (standard == 2) {
            ctx[0] = static_cast<uint32_t>(av1SdbVa >> 32);
            ctx[1] = static_cast<uint32_t>(av1SdbVa);
        }
        ctx[2] = 2;
        const uint64_t lumaStride = tenBitOut ? 0x20000ull : 0x10000ull;
        const uint64_t chromaStride = tenBitOut ? 0x10000ull : 0x8000ull;
        fillDpbSlot(ctx + 3 + 0 * 15, dpbLuma0, 256, dpbLuma0 + lumaStride, dpbLuma0 + lumaStride + chromaStride);
        fillDpbSlot(ctx + 3 + 1 * 15, dpbLuma1, 256, dpbLuma1 + lumaStride, dpbLuma1 + lumaStride + chromaStride);
        appendPkt(0x00000011, ctx, 1029, pos);
        // bitstream + feedback + optional stats + intra_refresh + qp_map + input/output format + OP_ENCODE
        const uint32_t bs[] = {0, static_cast<uint32_t>(bsVa >> 32), static_cast<uint32_t>(bsVa), 65536, 0};
        appendPkt(0x00000012, bs, 5, pos);
        const uint32_t fb[] = {0, static_cast<uint32_t>(fbVa >> 32), static_cast<uint32_t>(fbVa), 16, 56};
        appendPkt(0x00000015, fb, 5, pos);
        if (withStats) {
            const uint32_t s[] = {1, static_cast<uint32_t>(statsVa >> 32), static_cast<uint32_t>(statsVa)};
            appendPkt(0x0000001a, s, 3, pos);
        }
        const uint32_t ir[] = {0, 0, 0};
        appendPkt(0x00000010, ir, 3, pos);
        const uint32_t qm[] = {0, 0, 0, 0};
        appendPkt(0x00000014, qm, 4, pos);
        const uint32_t infmt[] = {0, rgbIn ? 1u : 0u, 0, rgbIn ? 1u : 0u, 0, 0, rgbIn ? 4u : 0u};
        appendPkt(0x0000000c, infmt, 7, pos);
        const uint32_t outfmt[] = {0, 1, 0, 0, tenBitOut ? 1u : 0u};
        appendPkt(0x0000000d, outfmt, 5, pos);
        appendPkt(0x01000003, nullptr, 0, pos);
        st.ib[3] = static_cast<uint32_t>(pos * sizeof(uint32_t));
        st.ib[taskSizeIdx] = static_cast<uint32_t>((pos - 10) * sizeof(uint32_t));
        st.ibBytes = st.ib[3];
    };

    const IbMappings maps {
        [](void *opaque, uint64_t addr, uint32_t bytes, uint32_t *dest) {
            const auto &s = *static_cast<const State *>(opaque);
            if (addr != 0x10000 || bytes != s.ibBytes) return false;
            std::memcpy(dest, s.ib, bytes);
            return true;
        },
        nullptr,
        [](void *opaque, uint64_t addr, uint32_t bytes) {
            const auto &s = *static_cast<const State *>(opaque);
            if (!s.allowWrite) return false;
            return (addr == bsVa && bytes <= 65536) || (addr == fbVa && bytes == 56) ||
                   (addr == statsVa && bytes == 56);
        },
        [](void *opaque, uint64_t addr, uint32_t bytes) {
            const auto &s = *static_cast<const State *>(opaque);
            if (!s.allowRw) return false;
            if (addr == sessionVa && bytes == 128 * 1024) return true;
            if (addr == av1SdbVa && bytes == 947200) return s.allowSdb;
            if (addr >= dpbLuma0 && addr + bytes <= dpbLuma0 + 0x40000) return true;
            if (addr >= dpbLuma1 && addr + bytes <= dpbLuma1 + 0x40000) return true;
            return false;
        },
        &st,
        [](void *opaque, uint64_t addr, uint32_t bytes) {
            const auto &s = *static_cast<const State *>(opaque);
            if (!s.allowRead) return false;
            if (addr == inLumaVa && bytes <= 131072) return true;
            if (addr == inChromaVa && bytes <= 32768) return true;
            if (addr == av1CdfVa && bytes == 81920) return s.allowCdf;
            return false;
        },
    };
    uint32_t sealed[2048] {};
    BatchUsage usage {};
    const auto runStage = [&] {
        const IbRange r {0x10000, st.ibBytes};
        return stage_video_ibs(&r, 1, sealed, 2048, 0x2000, kValidatedUserEngines, maps, usage);
    };

    buildFrame(1, false, false, true);
    bool ok = check(runStage() == st.ibBytes / 4 && usage.engines == (1u << 2) &&
                    usage.codecs == RDNA4N_VIDEO_DISABLE_AVC,
                    "VCN 5.0 H.264 encode frame validates all BO mappings, DPB slots, and stats");
    st.allowWrite = false;
    ok &= check(!runStage() && !usage.engines, "encode frame rejects unmapped bitstream/feedback write targets");
    st.allowWrite = true;
    st.allowRead = false;
    ok &= check(!runStage() && !usage.engines, "encode frame rejects unreadable input picture planes");
    st.allowRead = true;
    // Inject non-zero word in pre-encode section of ctx2
    const size_t ctxStart = (st.ibBytes / 4) - 2 - 7 - 9 - 6 - 5 - 5 - 7 - 7 - 1031;
    st.ib[ctxStart + 5 + 34 * 15] = 0x1000;
    ok &= check(!runStage() && !usage.engines, "encode frame rejects non-zero pre-encode slot injection");
    st.ib[ctxStart + 5 + 34 * 15] = 0;
    // Unbind DPB slot 0 while H.264 ref_list0 references slot 0
    std::memset(st.ib + ctxStart + 5, 0, 15 * sizeof(uint32_t));
    ok &= check(!runStage() && !usage.engines, "encode frame rejects active reference slot missing from DPB");

    buildFrame(0, true, true, false);
    ok &= check(runStage() == st.ibBytes / 4 && usage.engines == (1u << 2) &&
                usage.codecs == RDNA4N_VIDEO_DISABLE_HEVC,
                "VCN 5.0 10-bit HEVC encode with RGB input validates cleanly");

    buildFrame(2, false, false, false);
    ok &= check(runStage() == st.ibBytes / 4 && usage.engines == (1u << 2) &&
                usage.codecs == RDNA4N_VIDEO_DISABLE_AV1,
                "VCN 5.0 AV1 encode frame validates CDF default table, SDB context, and OBU instructions");
    st.allowCdf = false;
    ok &= check(!runStage() && !usage.engines, "AV1 encode frame rejects unmapped CDF default table");
    st.allowCdf = true;
    st.allowSdb = false;
    ok &= check(!runStage() && !usage.engines, "AV1 encode frame rejects unmapped SDB context buffer");
    st.allowSdb = true;

    // B-slice and picture-type consistency validation (H.264, HEVC, and AV1 B-frames)
    constexpr uint64_t dpbLuma2 = 0x380000;
    constexpr uint64_t dpbLuma3 = 0x3c0000;
    struct BState {
        uint32_t ib[2048] {};
        uint32_t ibBytes = 0;
    } bst;
    const auto bAppend = [&](uint32_t op, const uint32_t *payload, size_t n, size_t &pos) {
        bst.ib[pos++] = static_cast<uint32_t>((n + 2) * sizeof(uint32_t));
        bst.ib[pos++] = op;
        for (size_t i = 0; i < n; ++i) bst.ib[pos++] = payload[i];
    };
    const IbMappings bMaps {
        [](void *opaque, uint64_t addr, uint32_t bytes, uint32_t *dest) {
            const auto &s = *static_cast<const BState *>(opaque);
            if (addr != 0x10000 || bytes != s.ibBytes) return false;
            std::memcpy(dest, s.ib, bytes);
            return true;
        },
        nullptr,
        [](void *, uint64_t addr, uint32_t bytes) {
            return (addr == bsVa && bytes <= 65536) || (addr == fbVa && bytes == 56);
        },
        [](void *, uint64_t addr, uint32_t bytes) {
            if (addr == sessionVa && bytes == 128 * 1024) return true;
            if (addr == av1SdbVa && bytes == 947200) return true;
            if (addr >= dpbLuma0 && addr + bytes <= dpbLuma0 + 0x40000) return true;
            if (addr >= dpbLuma1 && addr + bytes <= dpbLuma1 + 0x40000) return true;
            if (addr >= dpbLuma2 && addr + bytes <= dpbLuma2 + 0x40000) return true;
            if (addr >= dpbLuma3 && addr + bytes <= dpbLuma3 + 0x40000) return true;
            return false;
        },
        &bst,
        [](void *, uint64_t addr, uint32_t bytes) {
            return (addr == inLumaVa && bytes <= 131072) || (addr == inChromaVa && bytes <= 32768) ||
                   (addr == av1CdfVa && bytes == 81920);
        },
    };
    const auto runBStage = [&] {
        const IbRange r {0x10000, bst.ibBytes};
        return stage_video_ibs(&r, 1, sealed, 2048, 0x2000, kValidatedUserEngines, bMaps, usage);
    };
    const auto buildCustomFrame = [&](uint32_t standard, uint32_t picType, uint32_t reconSlot,
                                      bool h264BPicEn, uint32_t h264L0Cnt, uint32_t h264L1Cnt,
                                      uint32_t h264L0Slot, uint32_t h264L1Slot,
                                      uint32_t h264Lsm1List, uint32_t h264Lsm1Idx,
                                      uint32_t av1Ref0, uint32_t av1Ref3, uint32_t av1Ref6,
                                      uint32_t av1Lsm0, uint32_t av1Lsm1,
                                      uint32_t numDpbSlots) {
        std::memset(bst.ib, 0, sizeof(bst.ib));
        size_t pos = 0;
        bst.ib[pos++] = 16; bst.ib[pos++] = 0x30000001; bst.ib[pos++] = 2; bst.ib[pos++] = 0;
        const uint32_t si[] = {0x1000a, static_cast<uint32_t>(sessionVa >> 32), static_cast<uint32_t>(sessionVa), 0};
        bAppend(0x01, si, 4, pos);
        const size_t taskSizeIdx = pos + 2;
        const uint32_t ti[] = {0, 1, 1};
        bAppend(0x02, ti, 3, pos);
        const uint32_t sinit[10] = {standard, 256, 128, 0, 0, 0, 0, 0, 0, 0};
        bAppend(0x03, sinit, 10, pos);
        if (standard == 1) {
            const uint32_t sc[] = {0, 128};
            bAppend(0x00200001, sc, 2, pos);
            const uint32_t sm[] = {0, 1, 0, 1, 1, 1, 100, 40, h264BPicEn ? 1u : 0u, 0};
            bAppend(0x00200002, sm, 10, pos);
            const uint32_t db[] = {0, 0, 0, 0, 0};
            bAppend(0x00200004, db, 5, pos);
            uint32_t sh[48] {};
            sh[16] = 1; sh[17] = 8; sh[18] = 0x00020000; sh[20] = 0;
            bAppend(0x0000000b, sh, 48, pos);
        } else if (standard == 0) {
            const uint32_t sc[] = {0, 8, 8};
            bAppend(0x00100001, sc, 3, pos);
            const uint32_t sm[] = {0, 1, 1, 0, 0, 1, 1, 1, 0, 1};
            bAppend(0x00100002, sm, 10, pos);
            const uint32_t db[] = {1, 0, 0, 0, 0, 0, 1};
            bAppend(0x00100003, db, 7, pos);
            uint32_t sh[48] {};
            sh[16] = 1; sh[17] = 16; sh[18] = 0x00010001; sh[20] = 0;
            bAppend(0x0000000b, sh, 48, pos);
        } else {
            uint32_t sm[48] {};
            sm[1] = 0x10;
            bAppend(0x00300001, sm, 48, pos);
            uint32_t tc[88] {};
            tc[0] = 1; tc[1] = 1; tc[2] = 4; tc[4] = 2; tc[20] = 1; tc[85] = 2; tc[86] = 0; tc[87] = 3;
            bAppend(0x00300002, tc, 88, pos);
            const uint32_t bsInst[] = {12, 2, 1, 16, 1, 16, 0x32000000, 8, 3, 8, 10, 8, 14, 8, 4, 8, 0};
            bAppend(0x00300003, bsInst, sizeof(bsInst) / sizeof(uint32_t), pos);
        }
        const uint32_t ep[10] = {
            picType, 65536,
            static_cast<uint32_t>(inLumaVa >> 32), static_cast<uint32_t>(inLumaVa),
            static_cast<uint32_t>(inChromaVa >> 32), static_cast<uint32_t>(inChromaVa),
            256, 128, 2, reconSlot,
        };
        bAppend(0x0000000f, ep, 10, pos);
        if (standard == 1) {
            uint32_t hp[75] {};
            hp[2] = (picType == 0u) ? 0u : 1u; // is_reference
            hp[5] = h264L0Slot;
            hp[37] = h264L0Cnt;
            hp[38] = h264L1Slot;
            hp[70] = h264L1Cnt;
            hp[71] = 0; hp[72] = 0;
            hp[73] = h264Lsm1List; hp[74] = h264Lsm1Idx;
            bAppend(0x00200003, hp, 75, pos);
        } else if (standard == 0) {
            if (h264BPicEn) {
                // Extended 152-byte VCN 5.0 HEVC encode params with dual L0/L1 lists & LSM
                uint32_t hp[36] {};
                hp[0] = h264L0Slot;
                hp[15] = h264L0Cnt;
                hp[16] = h264L1Slot;
                hp[31] = h264L1Cnt;
                hp[32] = 0; hp[33] = 0;
                hp[34] = h264Lsm1List; hp[35] = h264Lsm1Idx;
                bAppend(0x00100004, hp, 36, pos);
            } else {
                uint32_t hp[17] {};
                hp[0] = h264L0Slot;
                hp[15] = (picType == 2u) ? 0u : 1u;
                bAppend(0x00100004, hp, 17, pos);
            }
        } else {
            uint32_t ap[10] = {av1Ref0, UINT32_MAX, UINT32_MAX, av1Ref3, UINT32_MAX, UINT32_MAX, av1Ref6,
                               av1Lsm0, av1Lsm1, 1};
            bAppend(0x00300004, ap, 10, pos);
            const uint32_t cdf[] = {1, static_cast<uint32_t>(av1CdfVa >> 32), static_cast<uint32_t>(av1CdfVa)};
            bAppend(0x00000019, cdf, 3, pos);
        }
        uint32_t ctx[1029] {};
        if (standard == 2) {
            ctx[0] = static_cast<uint32_t>(av1SdbVa >> 32);
            ctx[1] = static_cast<uint32_t>(av1SdbVa);
        }
        ctx[2] = numDpbSlots;
        const uint64_t slotVas[4] = {dpbLuma0, dpbLuma1, dpbLuma2, dpbLuma3};
        for (uint32_t s = 0; s < numDpbSlots && s < 4; ++s) {
            fillDpbSlot(ctx + 3 + s * 15, slotVas[s], 256, slotVas[s] + 0x10000ull, slotVas[s] + 0x18000ull);
        }
        bAppend(0x00000011, ctx, 1029, pos);
        const uint32_t bs[] = {0, static_cast<uint32_t>(bsVa >> 32), static_cast<uint32_t>(bsVa), 65536, 0};
        bAppend(0x00000012, bs, 5, pos);
        const uint32_t fb[] = {0, static_cast<uint32_t>(fbVa >> 32), static_cast<uint32_t>(fbVa), 16, 56};
        bAppend(0x00000015, fb, 5, pos);
        const uint32_t ir[] = {0, 0, 0};
        bAppend(0x00000010, ir, 3, pos);
        const uint32_t qm[] = {0, 0, 0, 0};
        bAppend(0x00000014, qm, 4, pos);
        const uint32_t infmt[] = {0, 0, 0, 0, 0, 0, 0};
        bAppend(0x0000000c, infmt, 7, pos);
        const uint32_t outfmt[] = {0, 1, 0, 0, 0};
        bAppend(0x0000000d, outfmt, 5, pos);
        bAppend(0x01000003, nullptr, 0, pos);
        bst.ib[3] = static_cast<uint32_t>(pos * sizeof(uint32_t));
        bst.ib[taskSizeIdx] = static_cast<uint32_t>((pos - 10) * sizeof(uint32_t));
        bst.ibBytes = bst.ib[3];
    };

    // Positive: H.264 B-slice (3-slot DPB, distinct reconIdx=2, L0=0, L1=1)
    buildCustomFrame(1, 0, 2, true, 1, 1, 0, 1, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3);
    ok &= check(runBStage() == bst.ibBytes / 4 && usage.codecs == RDNA4N_VIDEO_DISABLE_AVC,
                "VCN 5.0 H.264 B-slice with L0/L1 refs and distinct recon slot validates");
    // Positive: H.264 I-slice and HEVC I-slice
    buildCustomFrame(1, 2, 0, true, 0, 0, 0, UINT32_MAX, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 2);
    ok &= check(runBStage() == bst.ibBytes / 4, "VCN 5.0 H.264 I-slice with zero refs validates");
    buildCustomFrame(0, 2, 0, false, 0, 0, 0, 0, 0, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 2);
    ok &= check(runBStage() == bst.ibBytes / 4, "VCN 5.0 HEVC I-slice with zero refs validates");
    // Positive: HEVC B-slice (152-byte dual-list L0/L1, 3-slot DPB, distinct reconIdx=2)
    buildCustomFrame(0, 0, 2, true, 1, 1, 0, 1, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3);
    ok &= check(runBStage() == bst.ibBytes / 4 && usage.codecs == RDNA4N_VIDEO_DISABLE_HEVC,
                "VCN 5.0 HEVC B-slice with dual L0/L1 refs and distinct recon slot validates");
    // Positive: HEVC hierarchical pyramid leaf B-slice (4-slot DPB, L0=2, L1=1, reconIdx=3)
    buildCustomFrame(0, 0, 3, true, 1, 1, 2, 1, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 4);
    ok &= check(runBStage() == bst.ibBytes / 4 && usage.codecs == RDNA4N_VIDEO_DISABLE_HEVC,
                "VCN 5.0 HEVC hierarchical pyramid B-slice (4-slot DPB) validates");
    // Negative: HEVC B-slice rejected fail-closed when 76-byte L0-only packet is submitted
    buildCustomFrame(0, 0, 1, false, 0, 0, 0, 0, 0, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 2);
    ok &= check(!runBStage() && !usage.engines, "VCN 5.0 HEVC B-slice rejected without L1 reference list");
    // Negative: HEVC B-slice missing L1 ref
    buildCustomFrame(0, 0, 2, true, 1, 0, 0, 1, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3);
    ok &= check(!runBStage() && !usage.engines, "HEVC B-slice rejected when num_active_references_l1==0");
    // Negative: HEVC B-slice with out-of-range LSM list_index
    buildCustomFrame(0, 0, 2, true, 1, 1, 0, 1, 1, 1, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3);
    ok &= check(!runBStage() && !usage.engines, "HEVC B-slice rejected when lsm list_index >= num_l1");
    // Negative: HEVC B-slice with both LSM entries pointing to L0
    buildCustomFrame(0, 0, 2, true, 1, 1, 0, 1, 0, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3);
    ok &= check(!runBStage() && !usage.engines, "HEVC B-slice rejected when LSM lacks distinct L0/L1 lists");
    // Negative: HEVC B-slice with unbound L1 DPB slot
    buildCustomFrame(0, 0, 1, true, 1, 1, 0, 2, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 2);
    ok &= check(!runBStage() && !usage.engines, "HEVC B-slice rejected when L1 reference slot is unbound");
    // Negative: HEVC B-slice with recon slot aliasing active L1 ref
    buildCustomFrame(0, 0, 1, true, 1, 1, 0, 1, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3);
    ok &= check(!runBStage() && !usage.engines, "HEVC B-slice rejected when reconIdx aliases active L1 ref");
    // Negative: HEVC P-slice with num_l1 != 0 / I-slice with num_l1 != 0
    buildCustomFrame(0, 1, 2, true, 1, 1, 0, 1, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3);
    ok &= check(!runBStage() && !usage.engines, "HEVC P-slice rejected when num_l1 != 0");
    buildCustomFrame(0, 2, 0, true, 0, 1, 0, 1, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 2);
    ok &= check(!runBStage() && !usage.engines, "HEVC I-slice rejected when num_l1 != 0");
    // Negative: H.264 B-slice with b_picture_enabled=0
    buildCustomFrame(1, 0, 2, false, 1, 1, 0, 1, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3);
    ok &= check(!runBStage() && !usage.engines, "H.264 B-slice rejected when b_picture_enabled=0");
    // Negative: H.264 B-slice missing L1 ref
    buildCustomFrame(1, 0, 2, true, 1, 0, 0, UINT32_MAX, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3);
    ok &= check(!runBStage() && !usage.engines, "H.264 B-slice rejected when num_active_references_l1==0");
    // Negative: H.264 B-slice with out-of-range LSM list_index
    buildCustomFrame(1, 0, 2, true, 1, 1, 0, 1, 1, 1, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3);
    ok &= check(!runBStage() && !usage.engines, "H.264 B-slice rejected when lsm list_index >= num_l1");
    // Negative: H.264 B-slice with unbound L1 DPB slot (slot 2 unbound when numDpbSlots=2)
    buildCustomFrame(1, 0, 1, true, 1, 1, 0, 2, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 2);
    ok &= check(!runBStage() && !usage.engines, "H.264 B-slice rejected when L1 reference slot is unbound");
    // Negative: H.264 B-slice with recon slot aliasing L1 reference
    buildCustomFrame(1, 0, 1, true, 1, 1, 0, 1, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3);
    ok &= check(!runBStage() && !usage.engines, "H.264 B-slice rejected when reconIdx aliases active L1 ref");
    // Negative: H.264 P-slice with L1 refs / I-slice with L0 refs
    buildCustomFrame(1, 1, 2, true, 1, 1, 0, 1, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3);
    ok &= check(!runBStage() && !usage.engines, "H.264 P-slice rejected when num_l1 != 0");
    buildCustomFrame(1, 2, 1, true, 1, 0, 0, UINT32_MAX, 1, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 2);
    ok &= check(!runBStage() && !usage.engines, "H.264 I-slice rejected when num_l0 != 0");

    // Positive: AV1 bidirectional compound B-frame (LAST=0, ALTREF=1, recon=2) & unidirectional (LAST=0, GOLDEN=1)
    buildCustomFrame(2, 0, 2, false, 0, 0, 0, 0, 0, 0, 0, UINT32_MAX, 1, 0, 6, 3);
    ok &= check(runBStage() == bst.ibBytes / 4 && usage.codecs == RDNA4N_VIDEO_DISABLE_AV1,
                "VCN 5.0 AV1 bidirectional compound B-frame validates with distinct recon slot");
    buildCustomFrame(2, 0, 2, false, 0, 0, 0, 0, 0, 0, 0, 1, UINT32_MAX, 0, 3, 3);
    ok &= check(runBStage() == bst.ibBytes / 4 && usage.codecs == RDNA4N_VIDEO_DISABLE_AV1,
                "VCN 5.0 AV1 unidirectional compound B-frame validates");
    // Positive: AV1 KEY I-frame
    buildCustomFrame(2, 2, 0, false, 0, 0, 0, 0, 0, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 2);
    ok &= check(runBStage() == bst.ibBytes / 4, "VCN 5.0 AV1 KEY I-frame with zero refs validates");
    // Negative: AV1 B-frame missing second LSM ref
    buildCustomFrame(2, 0, 2, false, 0, 0, 0, 0, 0, 0, 0, UINT32_MAX, 1, 0, UINT32_MAX, 3);
    ok &= check(!runBStage() && !usage.engines, "AV1 compound B-frame rejected when lsm[1] is absent");
    // Negative: AV1 B-frame with duplicate LSM refs
    buildCustomFrame(2, 0, 2, false, 0, 0, 0, 0, 0, 0, 0, UINT32_MAX, 1, 0, 0, 3);
    ok &= check(!runBStage() && !usage.engines, "AV1 compound B-frame rejected when lsm[0]==lsm[1]");
    // Negative: AV1 B-frame with lsm[1] referencing empty ref_frames entry
    buildCustomFrame(2, 0, 2, false, 0, 0, 0, 0, 0, 0, 0, UINT32_MAX, UINT32_MAX, 0, 6, 3);
    ok &= check(!runBStage() && !usage.engines, "AV1 compound B-frame rejected when lsm[1] points to unused ref");
    // Negative: AV1 B-frame with reconIdx aliasing ALTREF slot
    buildCustomFrame(2, 0, 1, false, 0, 0, 0, 0, 0, 0, 0, UINT32_MAX, 1, 0, 6, 3);
    ok &= check(!runBStage() && !usage.engines, "AV1 compound B-frame rejected when reconIdx aliases ALTREF ref");
    // Negative: AV1 I-frame with populated ref_frames
    buildCustomFrame(2, 2, 1, false, 0, 0, 0, 0, 0, 0, 0, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 2);
    ok &= check(!runBStage() && !usage.engines, "AV1 I-frame rejected when ref_frames is populated");
    return ok;
}

static bool test_vcn_powerup_short_vblank_guard() {
    struct MockDcn {
        std::unordered_map<uint32_t, uint32_t> seg1;
        std::unordered_map<uint32_t, uint32_t> seg2;
        std::vector<std::string> events;
        uint32_t pinCalls = 0u;
        uint32_t unpinCalls = 0u;
        bool pinOk = true;
        bool uclkUnpinned = false;
        bool unpinOk = true;

        void setOtgDto(uint32_t pipe, bool enabled, uint32_t hTotal, uint32_t vActive,
                       uint32_t vTotal, uint64_t pixClkHz, uint32_t refClkHz = 720000000u) {
            const uint32_t st = pipe * kSeg2OtgStride;
            seg2[kSeg2Otg0Control + st] = enabled ? kOtgMasterEnMask : 0u;
            seg2[kSeg2Otg0HTotal + st] = hTotal - 1u;
            seg2[kSeg2Otg0VTotal + st] = vTotal - 1u;
            constexpr uint32_t vBlankEnd = 16u;
            const uint32_t vBlankStart = vBlankEnd + vActive;
            seg2[kSeg2Otg0VBlankSE + st] = (vBlankEnd << 16) | vBlankStart;

            if (pixClkHz > 0ull) {
                const uint32_t intPart = static_cast<uint32_t>(pixClkHz / refClkHz);
                const uint32_t phase = static_cast<uint32_t>(pixClkHz % refClkHz);
                const uint32_t shift = pipe * 5u + 1u;
                seg1[kSeg1Otg0PixRateCntl + pipe * kSeg1OtgPixStride] = kDpDtoActiveMask;
                seg1[kSeg1OtgPixRateDiv] = (seg1[kSeg1OtgPixRateDiv] & ~(0xFu << shift)) | ((intPart & 0xFu) << shift);
                seg1[kSeg1DpDto0Phase + pipe * kSeg1OtgPixStride] = phase;
                seg1[kSeg1DpDto0Modulo + pipe * kSeg1OtgPixStride] = refClkHz;
            }
        }

        PstateGuardHw hw() {
            PstateGuardHw h {};
            h.ctx = this;
            h.readSeg1 = [](void *c, uint32_t off) -> uint32_t {
                const auto &m = static_cast<MockDcn *>(c)->seg1;
                const auto it = m.find(off);
                return (it != m.end()) ? it->second : 0u;
            };
            h.readSeg2 = [](void *c, uint32_t off) -> uint32_t {
                const auto &m = static_cast<MockDcn *>(c)->seg2;
                const auto it = m.find(off);
                return (it != m.end()) ? it->second : 0u;
            };
            h.writeSeg2 = [](void *c, uint32_t off, uint32_t val) -> bool {
                auto *d = static_cast<MockDcn *>(c);
                d->seg2[off] = val;
                if (off == kSeg2DramStateCntl) {
                    char buf[32];
                    std::snprintf(buf, sizeof(buf), "wr:%08x", val);
                    d->events.push_back(buf);
                }
                return true;
            };
            h.pinUclkTop = [](void *c) -> bool {
                auto *d = static_cast<MockDcn *>(c);
                ++d->pinCalls;
                d->events.push_back("pin");
                if (d->pinOk) d->uclkUnpinned = false;
                return d->pinOk;
            };
            h.isUclkUnpinned = [](void *c) -> bool {
                return static_cast<MockDcn *>(c)->uclkUnpinned;
            };
            h.unpinUclk = [](void *c) -> bool {
                auto *d = static_cast<MockDcn *>(c);
                ++d->unpinCalls;
                d->events.push_back("unpin");
                if (d->unpinOk) d->uclkUnpinned = true;
                return d->unpinOk;
            };
            return h;
        }
    };

    bool ok = true;

    // 1. Register bit transforms: disallow sets bits 5:4 = 10, allow sets bits 5:4 = 11, preserving other bits.
    ok &= check(dram_state_force_disallow(0x00000000u) == 0x00000020u &&
                dram_state_force_disallow(0x00000030u) == 0x00000020u &&
                dram_state_force_disallow(0xABCD0013u) == 0xABCD0023u &&
                dram_state_force_allow(0x00000000u) == 0x00000030u &&
                dram_state_force_allow(0x00000020u) == 0x00000030u &&
                dram_state_force_allow(0xABCD0003u) == 0xABCD0033u,
                "dram_state_force_disallow / dram_state_force_allow toggle bits 5:4 and preserve unrelated bits");

    // 2. Headless / all OTGs inactive: guard does not pin UCLK or touch DCHUBBUB_ARB_DRAM_STATE_CNTL.
    {
        MockDcn dcn;
        dcn.seg2[kSeg2DramStateCntl] = 0x00000003u;
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(!g.engaged() && !g.uclkPinAttempted() && dcn.pinCalls == 0u && dcn.events.empty(),
                        "headless / inactive OTGs skip short-vblank PowerUpVcn guard");
        }
        ok &= check(dcn.seg2[kSeg2DramStateCntl] == 0x00000003u,
                    "headless skip leaves DCHUBBUB_ARB_DRAM_STATE_CNTL untouched");
    }

    // 3. Long-vblank active display (1920x1080@60Hz -> 666 us >= 600 us): guard does not engage.
    {
        MockDcn dcn;
        dcn.seg2[kSeg2DramStateCntl] = 0x00000000u;
        dcn.setOtgDto(1u, true, 2200u, 1080u, 1125u, 148500000ull);
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(!g.engaged() && g.probe().activePipeMask == (1u << 1) &&
                        !g.probe().shortVblank && dcn.pinCalls == 0u && dcn.events.empty(),
                        "long-vblank active OTG does not engage PowerUpVcn guard or pin UCLK");
        }
    }

    // 4. Multi-pipe scan: OTG0 long-vblank, OTG2 short-vblank (2560x1440@240Hz -> ~166 us < 600 us).
    //    Verifies UCLK pin fires first, then DRAM_STATE_CNTL is forced ALLOW (bits 5:4 = 11) and
    //    unconditionally restored on scope exit (never force-disallow, which deadlocks SMU 14.0.x PMFW).
    {
        MockDcn dcn;
        constexpr uint32_t kOrigReg = 0x00000013u; // FORCE_VALUE=1, FORCE_ENABLE=0, SR bits [1:0]=3
        constexpr uint32_t kAllowReg = 0x00000033u; // FORCE_ENABLE=1, FORCE_VALUE=1, SR bits [1:0]=3
        dcn.seg2[kSeg2DramStateCntl] = kOrigReg;
        dcn.setOtgDto(0u, true, 2200u, 1080u, 1125u, 148500000ull);
        dcn.setOtgDto(2u, true, 2640u, 1440u, 1500u, 950000000ull);
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(g.engaged() && g.uclkPinAttempted() && g.uclkPinned() && g.regModified() &&
                        g.probe().activePipeMask == ((1u << 0) | (1u << 2)) &&
                        g.probe().triggerPipe == 2u && g.probe().minVblankUs < rdna4pwr::kUclkUnpinMinVblankUs &&
                        dcn.seg2[kSeg2DramStateCntl] == kAllowReg,
                        "short-vblank on non-zero OTG pins UCLK then forces DRAM_STATE_CNTL ALLOW");
            dcn.events.push_back("powerup_fail");
        }
        ok &= check(dcn.seg2[kSeg2DramStateCntl] == kOrigReg &&
                    dcn.events.size() == 4u &&
                    dcn.events[0] == "pin" &&
                    dcn.events[1] == "wr:00000033" &&
                    dcn.events[2] == "powerup_fail" &&
                    dcn.events[3] == "wr:00000013",
                    "RAII guard pins UCLK -> forces ALLOW -> restores orig unconditionally");
    }

    // 4b. Fail-closed: if pinUclkTop fails, guard must NOT force ALLOW_PSTATE_CHANGE=1.
    {
        MockDcn dcn;
        dcn.pinOk = false;
        constexpr uint32_t kOrigReg = 0x20001002u;
        dcn.seg2[kSeg2DramStateCntl] = kOrigReg;
        dcn.setOtgDto(0u, true, 4000u, 2160u, 2222u, 1408000000ull);
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(g.engaged() && g.uclkPinAttempted() && !g.uclkPinned() && !g.regModified() &&
                        dcn.seg2[kSeg2DramStateCntl] == kOrigReg,
                        "short-vblank guard fails closed (no DRAM_STATE_CNTL write) when UCLK pin fails");
        }
        ok &= check(dcn.seg2[kSeg2DramStateCntl] == kOrigReg && dcn.events.size() == 1u &&
                    dcn.events[0] == "pin",
                    "failed UCLK pin emits no register writes on entry or exit");
    }

    // 5. Non-DTO (HDMI PHYPLL) active pipe using HUBPREQ_REF_FREQ_TO_PIX_FREQ fallback + custom HW watermark.
    {
        MockDcn dcn;
        dcn.seg2[kSeg2DramStateCntl] = 0x00000030u; // already force-allow -> no-op write
        dcn.seg2[kSeg2UclkPstateWmA] = 750u * kDchubRefclkMhz; // 750 us HW watermark > 600 us floor
        dcn.setOtgDto(3u, true, 2200u, 1080u, 1125u, 0ull); // DP DTO inactive
        // 50 MHz / 148.5 MHz * 2^19 = 176528 -> vblank = (45*2200*1e6)/148.5e6 = ~666 us (< 750 us HW WM!)
        dcn.seg2[kSeg2HubpReq0RefPix + 3u * kSeg2HubpStride] = 176528u;
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(g.engaged() && g.probe().triggerPipe == 3u &&
                        g.probe().watermarkUs == 750u && !g.regModified() &&
                        dcn.seg2[kSeg2DramStateCntl] == 0x00000030u,
                        "HUBPREQ ref-to-pix fallback and HW UCLK watermark (>600 us) engage UCLK-pin guard on OTG3");
            g.restore();
            ok &= check(dcn.seg2[kSeg2DramStateCntl] == 0x00000030u,
                        "explicit restore() leaves already-allow DRAM_STATE_CNTL untouched and is idempotent");
        }
        ok &= check(dcn.events.size() == 1u && dcn.events[0] == "pin",
                    "destructor after explicit restore() does not emit any register write");
    }

    // 6. UCLK unpin leak fix: single non-VRR >= 600 us pipe (666 us < 750 us HW WM)
    //    that was unpinned before VCN power-up -> restores DRAM_STATE_CNTL FIRST, then unpins UCLK.
    {
        MockDcn dcn;
        constexpr uint32_t kOrigReg = 0x00000013u;
        dcn.uclkUnpinned = true;
        dcn.seg2[kSeg2DramStateCntl] = kOrigReg;
        dcn.seg2[kSeg2UclkPstateWmA] = 750u * kDchubRefclkMhz;
        dcn.setOtgDto(0u, true, 2200u, 1080u, 1125u, 148500000ull); // vblank = 666 us (>= 600 us, < 750 us)
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(g.engaged() && g.uclkPinned() && g.uclkPinnedByGuard() && !dcn.uclkUnpinned &&
                        !g.probe().anyVrrActive && g.probe().minVblankUs >= rdna4pwr::kUclkUnpinMinVblankUs,
                        "600..750 us single non-VRR pipe records uclkPinnedByGuard=true");
            dcn.events.push_back("vcn_msg");
            g.restore();
            ok &= check(g.uclkUnpinAttempted() && g.uclkUnpinned() && dcn.uclkUnpinned &&
                        dcn.unpinCalls == 1u,
                        "restore() unpins UCLK when guard pinned it on single non-VRR >= 600 us pipe");
            // Explicit second restore() and destructor must be idempotent.
            g.restore();
        }
        ok &= check(dcn.unpinCalls == 1u &&
                    dcn.events.size() == 5u &&
                    dcn.events[0] == "pin" &&
                    dcn.events[1] == "wr:00000033" &&
                    dcn.events[2] == "vcn_msg" &&
                    dcn.events[3] == "wr:00000013" &&
                    dcn.events[4] == "unpin",
                    "restore() restores DRAM_STATE_CNTL before unpinning UCLK and is idempotent");
    }

    // 7. VRR active on a >= 600 us pipe must NOT unpin UCLK on restore.
    {
        MockDcn dcn;
        dcn.uclkUnpinned = true;
        dcn.seg2[kSeg2DramStateCntl] = 0x00000013u;
        dcn.seg2[kSeg2UclkPstateWmA] = 750u * kDchubRefclkMhz;
        dcn.setOtgDto(0u, true, 2200u, 1080u, 1125u, 148500000ull);
        dcn.seg2[kSeg2Otg0VTotalCtrl] = kOtgVrrActiveMask;
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(g.engaged() && g.uclkPinnedByGuard() && g.probe().anyVrrActive,
                        "VRR OTG_V_TOTAL_CONTROL sets probe.anyVrrActive");
        }
        ok &= check(dcn.unpinCalls == 0u && !dcn.uclkUnpinned,
                    "VRR-active pipe never unpins UCLK on restore");
    }

    // 7b. Failed MMIO read (0xFFFFFFFF) of OTG_V_TOTAL_CONTROL fails closed as VRR-active and blocks unpin.
    {
        MockDcn dcn;
        dcn.uclkUnpinned = true;
        dcn.seg2[kSeg2DramStateCntl] = 0x00000013u;
        dcn.seg2[kSeg2UclkPstateWmA] = 750u * kDchubRefclkMhz;
        dcn.setOtgDto(0u, true, 2200u, 1080u, 1125u, 148500000ull);
        dcn.seg2[kSeg2Otg0VTotalCtrl] = 0xFFFFFFFFu;
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(g.engaged() && g.uclkPinnedByGuard() && g.probe().anyVrrActive,
                        "0xFFFFFFFF OTG_V_TOTAL_CONTROL read fails closed as anyVrrActive=true");
        }
        ok &= check(dcn.unpinCalls == 0u && !dcn.uclkUnpinned,
                    "failed OTG_V_TOTAL_CONTROL read never unpins UCLK on restore");
    }

    // 8. Sub-600 us short-vblank pipes (166 us, 462 us, 599 us) must engage guard and NEVER unpin UCLK on restore.
    {
        MockDcn dcn;
        dcn.uclkUnpinned = true;
        dcn.seg2[kSeg2DramStateCntl] = 0x00000013u;
        dcn.setOtgDto(0u, true, 2640u, 1440u, 1500u, 950000000ull); // ~166 us < 600 us
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(g.engaged() && g.probe().minVblankUs < rdna4pwr::kUclkUnpinMinVblankUs,
                        "sub-600 us pipe (166 us) engages guard");
        }
        ok &= check(dcn.unpinCalls == 0u && !dcn.uclkUnpinned,
                    "sub-600 us pipe (166 us) never unpins UCLK on restore");
    }
    {
        MockDcn dcn;
        dcn.uclkUnpinned = true;
        dcn.seg2[kSeg2DramStateCntl] = 0x00000013u;
        // 462 us QHD@60Hz timing: (41 * 2720 * 1e6) / 241000000 = 462 us (< 600 us floor).
        dcn.setOtgDto(0u, true, 2720u, 1440u, 1481u, 241000000ull);
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(g.engaged() && g.probe().minVblankUs == 462u,
                        "462 us VBLANK pipe engages PowerUpVcn P-state guard");
        }
        ok &= check(dcn.unpinCalls == 0u && !dcn.uclkUnpinned,
                    "462 us VBLANK pipe holds UCLK pinned on restore");
    }
    {
        ShortVblankProbe p599 {};
        p599.activePipeMask = 1u;
        p599.minVblankUs = 599u;
        ShortVblankProbe p600 = p599;
        p600.minVblankUs = 600u;
        ok &= check(!should_unpin_uclk_on_restore(true, p599) &&
                    should_unpin_uclk_on_restore(true, p600),
                    "should_unpin_uclk_on_restore holds UCLK at 599 us and allows unpin at 600 us");
    }

    // 9. Multi-pipe active displays (even with >= 600 us vblank) must NOT unpin UCLK on restore.
    {
        MockDcn dcn;
        dcn.uclkUnpinned = true;
        dcn.seg2[kSeg2DramStateCntl] = 0x00000013u;
        dcn.seg2[kSeg2UclkPstateWmA] = 750u * kDchubRefclkMhz;
        dcn.setOtgDto(0u, true, 2200u, 1080u, 1125u, 148500000ull);
        dcn.setOtgDto(1u, true, 2200u, 1080u, 1125u, 148500000ull);
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(g.engaged() && g.probe().activePipeMask == 0x3u,
                        "multi-pipe 666 us display engages guard");
        }
        ok &= check(dcn.unpinCalls == 0u && !dcn.uclkUnpinned,
                    "multi-pipe display never unpins UCLK on restore");
    }

    // 10. Pipe where UCLK was already pinned before guard entry must NOT unpin UCLK on restore.
    {
        MockDcn dcn;
        dcn.uclkUnpinned = false;
        dcn.seg2[kSeg2DramStateCntl] = 0x00000013u;
        dcn.seg2[kSeg2UclkPstateWmA] = 750u * kDchubRefclkMhz;
        dcn.setOtgDto(0u, true, 2200u, 1080u, 1125u, 148500000ull);
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(g.engaged() && g.uclkPinned() && !g.uclkPinnedByGuard(),
                        "already-pinned UCLK sets uclkPinnedByGuard=false");
        }
        ok &= check(dcn.unpinCalls == 0u && !dcn.uclkUnpinned,
                    "already-pinned UCLK is never unpinned on restore");
    }

    // 11. PrimaryFb already pinned UCLK + set 0x30 (0x20001032): ScopedPowerUpPstateGuard must
    //     preserve 0x30 untouched on enter & restore and never unpin UCLK.
    {
        MockDcn dcn;
        dcn.uclkUnpinned = false;
        dcn.seg2[kSeg2DramStateCntl] = 0x20001032u;
        dcn.seg2[kSeg2UclkPstateWmA] = 750u * kDchubRefclkMhz;
        dcn.setOtgDto(0u, true, 4000u, 2160u, 2220u, 1480000000ull); // short vblank (~162 us < 750 us)
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(g.engaged() && !g.regModified() && g.savedReg() == 0x20001032u &&
                        g.guardedReg() == 0x20001032u &&
                        dcn.events.size() == 1u && dcn.events[0] == "pin",
                        "ScopedPowerUpPstateGuard preserves already-forced 0x30 without writing");
        }
        ok &= check(dcn.seg2[kSeg2DramStateCntl] == 0x20001032u &&
                    dcn.events.size() == 1u && dcn.events[0] == "pin" &&
                    dcn.unpinCalls == 0u && !dcn.uclkUnpinned,
                    "ScopedPowerUpPstateGuard::restore() keeps PrimaryFb 0x30 and pinned UCLK intact");
    }

    // 12. Even if isUclkUnpinned erroneously reports true while 0x30 is already forced on a
    //     >= 600 us pipe, ScopedPowerUpPstateGuard::restore() refuses to unpin UCLK.
    {
        MockDcn dcn;
        dcn.uclkUnpinned = true;
        dcn.seg2[kSeg2DramStateCntl] = 0x20001032u;
        dcn.seg2[kSeg2UclkPstateWmA] = 750u * kDchubRefclkMhz;
        dcn.setOtgDto(0u, true, 2200u, 1080u, 1125u, 148500000ull); // ~666 us (>= 600, < 750)
        {
            ScopedPowerUpPstateGuard g(dcn.hw());
            ok &= check(g.engaged() && !g.regModified(), "pre-forced 0x30 skips register write");
        }
        ok &= check(dcn.seg2[kSeg2DramStateCntl] == 0x20001032u && dcn.unpinCalls == 0u,
                    "ScopedPowerUpPstateGuard::restore() never unpins UCLK while 0x30 stays forced");
    }

    // 13. PrimaryFb ordering invariant: pin UCLK -> set 0x30 on short-vblank;
    //     clear 0x30 -> unpin UCLK on long-vblank/DPMS/S3; fail closed on pin or MMIO failure.
    {
        struct OrderTrace {
            uint32_t dramReg { 0x20001002u };
            bool pinOk { true };
            bool unpinOk { true };
            bool writeOk { true };
            std::vector<uint32_t> events {}; // 1=pin, 2=dal(0), 3=wr(force), 4=wr(clear), 5=dal(1), 6=unpin
        } tr;
        PrimaryUclkPstateOps ops {};
        ops.ctx = &tr;
        ops.pinUclkTop = [](void *c) -> bool {
            auto *t = static_cast<OrderTrace *>(c);
            t->events.push_back(1u);
            return t->pinOk;
        };
        ops.unpinUclk = [](void *c) -> bool {
            auto *t = static_cast<OrderTrace *>(c);
            t->events.push_back(6u);
            return t->unpinOk;
        };
        ops.setDalPstateAllow = [](void *c, bool allow) {
            auto *t = static_cast<OrderTrace *>(c);
            t->events.push_back(allow ? 5u : 2u);
        };
        ops.readDramState = [](void *c) -> uint32_t {
            return static_cast<OrderTrace *>(c)->dramReg;
        };
        ops.writeDramState = [](void *c, uint32_t val) -> bool {
            auto *t = static_cast<OrderTrace *>(c);
            if (!t->writeOk) return false;
            t->events.push_back(dram_state_is_force_allow(val) ? 3u : 4u);
            t->dramReg = val;
            return true;
        };

        // Failed pin must NEVER write 0x30 to DCHUBBUB_ARB_DRAM_STATE_CNTL.
        tr.pinOk = false;
        ok &= check(!pin_uclk_and_force_pstate_allow(ops, false) &&
                    tr.dramReg == 0x20001002u && tr.events.size() == 1u && tr.events[0] == 1u,
                    "failed UCLK pin never forces 0x30 on DRAM_STATE_CNTL");

        // Confirmed pin sets 0x30 strictly AFTER pinUclkTop succeeds.
        tr.pinOk = true;
        tr.events.clear();
        uint32_t before = 0u, after = 0u;
        ok &= check(pin_uclk_and_force_pstate_allow(ops, false, &before, &after) &&
                    before == 0x20001002u && after == 0x20001032u && tr.dramReg == 0x20001032u &&
                    tr.events.size() == 3u && tr.events[0] == 1u && tr.events[1] == 2u && tr.events[2] == 3u,
                    "short-vblank pin enforces exact order: pinUclkTop -> DALSMC(0) -> 0x39bc |= 0x30");

        // Failed clear (write error or 0xFFFFFFFF read) fails closed and NEVER calls unpinUclk.
        tr.writeOk = false;
        tr.events.clear();
        ok &= check(!clear_pstate_force_and_unpin_uclk(ops) && tr.dramReg == 0x20001032u &&
                    tr.events.empty(),
                    "failed 0x30 clear refuses to unpin UCLK (fail-closed)");
        tr.writeOk = true;
        tr.dramReg = 0xFFFFFFFFu;
        ok &= check(!clear_pstate_force_and_unpin_uclk(ops) && tr.events.empty(),
                    "0xFFFFFFFF DRAM_STATE_CNTL read refuses to unpin UCLK (fail-closed)");

        // Long-vblank / DPMS unpin clears 0x30 strictly BEFORE DALSMC(1) and unpinUclk.
        tr.dramReg = 0x20001032u;
        tr.events.clear();
        ok &= check(clear_pstate_force_and_unpin_uclk(ops, &before, &after) &&
                    before == 0x20001032u && after == 0x20001002u && tr.dramReg == 0x20001002u &&
                    tr.events.size() == 3u && tr.events[0] == 4u && tr.events[1] == 5u && tr.events[2] == 6u,
                    "unpin enforces exact order: 0x39bc &= ~0x30 -> DALSMC(1) -> unpinUclk");

        // S3 suspend clears 0x30 without unpinning UCLK.
        tr.dramReg = 0x20001032u;
        tr.events.clear();
        ok &= check(clear_pstate_force_allow(ops, &before, &after) &&
                    before == 0x20001032u && after == 0x20001002u && tr.dramReg == 0x20001002u &&
                    tr.events.size() == 1u && tr.events[0] == 4u,
                    "S3 suspend clears 0x30 cleanly without unpinning UCLK");
    }

    return ok;
}

bool test_vcn_ib_ring_buffer() {
    bool ok = true;
    garnet_vcn_ib_ring_t ring {};
    garnet_vcn_ib_ring_reset(&ring);

    // 4-slot VA layout sits strictly below kVaFirst (0x40000) with zero overlap.
    constexpr uint64_t kBaseVa = 0x2000ull;
    constexpr uint32_t kArenaPages = 14u;
    constexpr uint64_t kPageSz = 4096ull;
    for (uint32_t s = 0u; s < GARNET_VCN_IB_SLOTS; ++s) {
        const uint64_t va = garnet_vcn_ib_slot_base_va(kBaseVa, s, kArenaPages, kPageSz);
        ok &= check(va == kBaseVa + static_cast<uint64_t>(s) * kArenaPages * kPageSz &&
                    va + static_cast<uint64_t>(kArenaPages) * kPageSz <= 0x40000ull,
                    "4-slot VCN sealed IB VA window is disjoint and below kVaFirst");
    }

    // 4 back-to-back submits fill slots 0..3 with zero blocking even while retired=0.
    for (uint32_t i = 0u; i < GARNET_VCN_IB_SLOTS; ++i) {
        uint64_t waitSeq = 999ull;
        const uint32_t slot = garnet_vcn_ib_ring_acquire(&ring, /*retired_seq=*/0ull, &waitSeq);
        ok &= check(slot == i && waitSeq == 0ull,
                    "initial 4 pipelined submits acquire slots 0..3 without waiting");
        garnet_vcn_ib_ring_commit(&ring, slot, static_cast<uint64_t>(i + 10u));
    }

    // 5th submit wraps to slot 0: waits ONLY on slot 0's seq (10), not latest seq (13).
    {
        uint64_t waitSeq = 0ull;
        const uint32_t slot = garnet_vcn_ib_ring_acquire(&ring, /*retired_seq=*/9ull, &waitSeq);
        ok &= check(slot == 0u && waitSeq == 10ull,
                    "wraparound onto busy slot 0 requests wait on slot 0's seq (10)");
    }

    // Failed submit (without commit) does not advance next_slot.
    {
        uint64_t waitSeq = 999ull;
        const uint32_t slot = garnet_vcn_ib_ring_acquire(&ring, /*retired_seq=*/10ull, &waitSeq);
        ok &= check(slot == 0u && waitSeq == 0ull,
                    "retired slot 0 reuses cleanly with zero wait and stable cursor");
        garnet_vcn_ib_ring_commit(&ring, slot, 14ull);
    }

    // Next submit moves to slot 1: still in flight (seq 11 > retired 10) -> waits on 11.
    {
        uint64_t waitSeq = 0ull;
        const uint32_t slot = garnet_vcn_ib_ring_acquire(&ring, /*retired_seq=*/10ull, &waitSeq);
        ok &= check(slot == 1u && waitSeq == 11ull,
                    "slot 1 still in flight waits on seq 11 while slot 0 holds seq 14");
    }

    // Reset (session close / S3 restore) clears all 4 slots and resets cursor to 0.
    garnet_vcn_ib_ring_reset(&ring);
    {
        uint64_t waitSeq = 999ull;
        const uint32_t slot = garnet_vcn_ib_ring_acquire(&ring, 0ull, &waitSeq);
        ok &= check(slot == 0u && waitSeq == 0ull && ring.slot_seq[0] == 0ull && ring.slot_seq[3] == 0ull,
                    "reset clears all 4 VCN IB ring slots");
    }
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
    size_t tailWord = 0;
    ok &= check(stage_video_ibs(&decodeRange, 1, sealed, 1024, 0x2000, kValidatedUserEngines, decodeMappings, usage, &tailWord) == 39 &&
                tailWord == 960 &&
                usage.engines == (1u << 3) && usage.codecs == RDNA4N_VIDEO_DISABLE_AVC && sealed[8] == 0x2f00 &&
                std::memcmp(sealed + 960, mesaMessage, sizeof(mesaMessage)) == 0 &&
                !stage_video_ibs(&decodeRange, 1, sealed, 127, 0x2000, 1u << 3, decodeMappings, usage),
                "validated user decode staging seals descriptors outside the submitted IB, reports tailWord, and rejects overlapping arenas");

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
                stage_video_ibs(&encodeRange, 1, sealed, 1024, 0x2000, kValidatedUserEngines, encodeMappings, usage) == 17,
                "encode control checks the firmware interface and is admitted in kValidatedUserEngines");
    encodeControl[8] += 256;
    ok &= check(!stage_video_ibs(&encodeRange, 1, sealed, 1024, 0x2000, 1u << 2, encodeMappings, usage),
                "encode control rejects a short session mapping");
    encodeControl[8] -= 256;
    encodeControl[16] = 0x01000003;
    ok &= check(!stage_video_ibs(&encodeRange, 1, sealed, 1024, 0x2000, 1u << 2, encodeMappings, usage),
                "encode op without mandatory frame packets is rejected");
    ok &= check(!user_submit_mask(3, 1u << 1) && !user_submit_mask(3, 1u << 3) &&
                !user_submit_mask(0, kValidatedUserEngines) &&
                user_submit_mask(1, kValidatedUserEngines) == 1 && user_submit_mask(2, 0xe) == 2,
                "user submits require common engine validation, a validated codec engine, and a live VCN instance");
    ok &= test_encode_frame();
    ok &= test_decode_frame();
    ok &= test_vcn_control_and_prefix_switches();
    ok &= test_vcn_powerup_short_vblank_guard();
    ok &= test_vcn_ib_ring_buffer();
    return ok ? 0 : 1;
}
