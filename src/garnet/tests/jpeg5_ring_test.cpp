#include <cstdio>
#include <cstring>

#include "garnet_jpeg_v5.h"
#include "garnet_vt_jpeg_pure.h"

namespace {

bool check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    return cond;
}

struct MockJpegState {
    uint32_t userIb[GARNET_JPEG5_MAX_IB_DWORDS] {};
    uint32_t userIbBytes = 0;
    uint64_t ibVa = 0x10000ull;
    uint64_t bsVa = 0x100000ull;
    uint32_t bsMappedBytes = 65536u;
    uint64_t outVa = 0x400000ull;
    uint64_t outMappedBytes = 16ull * 1024ull * 1024ull;
};

amdgpu::vcn5::IbMappings makeMappings(MockJpegState *st) {
    amdgpu::vcn5::IbMappings m {};
    m.context = st;
    m.readIb = [](void *ctx, uint64_t addr, uint32_t bytes, uint32_t *dst) -> bool {
        const auto *s = static_cast<const MockJpegState *>(ctx);
        if (addr != s->ibVa || bytes != s->userIbBytes || bytes > sizeof(s->userIb)) return false;
        std::memcpy(dst, s->userIb, bytes);
        return true;
    };
    m.read = [](void *ctx, uint64_t addr, uint32_t bytes) -> bool {
        const auto *s = static_cast<const MockJpegState *>(ctx);
        if (bytes == 0 || addr < s->bsVa) return false;
        return (addr - s->bsVa) <= s->bsMappedBytes && bytes <= s->bsMappedBytes - (addr - s->bsVa);
    };
    m.write = [](void *ctx, uint64_t addr, uint32_t bytes) -> bool {
        const auto *s = static_cast<const MockJpegState *>(ctx);
        if (bytes == 0 || addr < s->outVa) return false;
        return (addr - s->outVa) <= s->outMappedBytes && bytes <= s->outMappedBytes - (addr - s->outVa);
    };
    return m;
}

bool testBootGateAndRingPackets() {
    bool ok = true;
    ok &= check(garnet_jpeg_boot_default(0, 0) == 1u, "garnet-jpeg defaults ON when boot-arg absent");
    ok &= check(garnet_jpeg_boot_default(1, 0) == 0u, "garnet-jpeg=0 disables hardware JPEG");
    ok &= check(garnet_jpeg_boot_default(1, 1) == 1u, "garnet-jpeg=1 keeps hardware JPEG enabled");
    ok &= check(garnet_jpeg_boot_default(1, 2) == 1u, "garnet-jpeg=2 keeps hardware JPEG enabled");
    ok &= check(garnet_jpeg_hw_admit(0, 1, 0, 0) == 0, "JPEG hw admit fails closed when opt-in is off");
    ok &= check(garnet_jpeg_hw_admit(1, 0, 0, 0) == 0, "JPEG hw admit fails closed when VCN is not ready");
    ok &= check(garnet_jpeg_hw_admit(1, 1, 1, 0) == 0, "JPEG hw admit fails closed when suspended");
    ok &= check(garnet_jpeg_hw_admit(1, 1, 0, 1) == 0, "JPEG hw admit fails closed when hung");
    ok &= check(garnet_jpeg_hw_admit(1, 1, 0, 0) == 1, "JPEG hw admit succeeds only when opt-in + healthy");

    uint32_t off = 0;
    ok &= check(garnet_jpeg5_ring_reserve(0, 0, 256, 16, &off) == 1 && off == 0,
                "JPEG ring reserve succeeds on empty ring");
    ok &= check(garnet_jpeg5_ring_reserve(0, 240, 256, 16, &off) == 0,
                "JPEG ring reserve preserves empty sentinel slot");
    ok &= check(garnet_jpeg5_ring_reserve(0, 238, 256, 16, &off) == 1 && off == 238,
                "JPEG ring reserve accepts exact fit before sentinel");
    ok &= check(garnet_jpeg5_ring_reserve(1, 0, 256, 16, &off) == 0,
                "JPEG ring reserve rejects odd pointer alignment");

    uint32_t ring[16] {};
    amdgpu::jpeg5::JpegRingPackets pkts(ring, 16);
    ok &= check(pkts.regWrite(GARNET_JPEG5_MM_CNTL, 0x6u) &&
                pkts.regWait(GARNET_JPEG5_MM_RB_RPTR, 0xFFFFFFFFu) &&
                pkts.fence(GARNET_JPEG5_MM_LMI_WR_BAR_LO_1, GARNET_JPEG5_MM_LMI_WR_BAR_HI_1,
                           GARNET_JPEG5_MM_JRBC_REF_DATA, GARNET_JPEG5_MM_INT_EN, 0x800000ull, 7u) &&
                pkts.nop() && pkts.size() == 13,
                "JpegRingPackets encodes write, wait, fence, and nop cleanly");
    ok &= check(!pkts.fence(GARNET_JPEG5_MM_LMI_WR_BAR_LO_1, GARNET_JPEG5_MM_LMI_WR_BAR_HI_1,
                            GARNET_JPEG5_MM_JRBC_REF_DATA, GARNET_JPEG5_MM_INT_EN, 0x800000ull, 8u) &&
                pkts.size() == 13,
                "JpegRingPackets rejects overflowing fence without partial write");
    return ok;
}

bool buildUserPlanAndIb(enum garnet_vt_jpeg_subsampling sub,
                        enum garnet_vt_jpeg_output_format fmt,
                        uint32_t swizzle,
                        const struct garnet_vt_jpeg_roi *crop,
                        MockJpegState *st,
                        uint32_t bsBytes) {
    struct garnet_vt_jpeg_info info {};
    info.width = 1920u;
    info.height = 1080u;
    info.precision = 8u;
    info.componentCount = (sub == GARNET_VT_JPEG_SUBSAMPLING_400) ? 1u : 3u;
    info.subsampling = sub;

    struct garnet_vt_jpeg_plan plan {};
    if (garnet_vt_jpeg_plan_decode(&info, fmt, swizzle, crop, &plan) != GARNET_VT_JPEG_OK) return false;

    size_t dwords = 0;
    if (garnet_vt_jpeg_build_ib(&plan, st->bsVa, bsBytes, st->outVa,
                                st->userIb, GARNET_JPEG5_MAX_IB_DWORDS, &dwords) != GARNET_VT_JPEG_OK) {
        return false;
    }
    st->userIbBytes = static_cast<uint32_t>(dwords * sizeof(uint32_t));
    return true;
}

bool testKernelIbValidation() {
    bool ok = true;
    MockJpegState st {};
    const auto maps = makeMappings(&st);
    uint32_t staged[GARNET_JPEG5_MAX_IB_DWORDS] {};
    amdgpu::jpeg5::JpegIbSummary sum {};

    // 1. Cross-test userspace VCN 5.0 IB builder against kernel validator across all chroma & FC modes
    ok &= check(buildUserPlanAndIb(GARNET_VT_JPEG_SUBSAMPLING_420, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                   GARNET_JPEG5_SWIZZLE_LINEAR, nullptr, &st, 4096u),
                "userspace builds 4:2:0 NV12 linear JPEG 5.0 IB");
    size_t n = amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps, &sum);
    ok &= check(n == st.userIbBytes / 4 && sum.bitstreamVa == st.bsVa && sum.bitstreamBytes == 4096u &&
                sum.outputVa == st.outVa && sum.pitchBytes == 2048u && sum.uvPitchBytes == 2048u &&
                !sum.fcEnabled && !sum.cropEnabled,
                "kernel stages valid 4:2:0 NV12 linear JPEG 5.0 IB");

    ok &= check(buildUserPlanAndIb(GARNET_VT_JPEG_SUBSAMPLING_444, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                   GARNET_JPEG5_SWIZZLE_4KB_2D, nullptr, &st, 2048u),
                "userspace builds 4:4:4 3-plane 8x8-tiled JPEG 5.0 IB");
    n = amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps, &sum);
    ok &= check(n == st.userIbBytes / 4 && sum.chromaOffset > 0 && sum.chromaVOffset > sum.chromaOffset,
                "kernel stages valid 4:4:4 3-plane tiled JPEG 5.0 IB");

    ok &= check(buildUserPlanAndIb(GARNET_VT_JPEG_SUBSAMPLING_400, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                   GARNET_JPEG5_SWIZZLE_LINEAR, nullptr, &st, 1024u),
                "userspace builds 4:0:0 grayscale JPEG 5.0 IB");
    n = amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps, &sum);
    ok &= check(n == st.userIbBytes / 4 && sum.uvPitchBytes == 0 && sum.chromaOffset == 0 && sum.chromaVOffset == 0,
                "kernel stages valid 4:0:0 grayscale JPEG 5.0 IB");

    const struct garnet_vt_jpeg_roi roi {64u, 32u, 320u, 240u};
    ok &= check(buildUserPlanAndIb(GARNET_VT_JPEG_SUBSAMPLING_420, GARNET_VT_JPEG_FMT_RGBA8,
                                   GARNET_JPEG5_SWIZZLE_LINEAR, &roi, &st, 4096u),
                "userspace builds FC RGBA8 + ROI crop JPEG 5.0 IB");
    n = amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps, &sum);
    ok &= check(n == st.userIbBytes / 4 && sum.fcEnabled && sum.cropEnabled && sum.pitchBytes == 1280u,
                "kernel stages valid FC RGBA8 + ROI crop JPEG 5.0 IB");

    // 2. Adversarial fail-closed rejections (starting from valid 4:2:0 IB)
    ok &= check(buildUserPlanAndIb(GARNET_VT_JPEG_SUBSAMPLING_420, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                   GARNET_JPEG5_SWIZZLE_LINEAR, nullptr, &st, 4096u),
                "prepare baseline valid IB for negative mutation checks");
    const uint32_t savedBytes = st.userIbBytes;
    uint32_t savedIb[GARNET_JPEG5_MAX_IB_DWORDS] {};
    std::memcpy(savedIb, st.userIb, savedBytes);

    const auto restore = [&] {
        std::memcpy(st.userIb, savedIb, savedBytes);
        st.userIbBytes = savedBytes;
    };

    // Unlisted register write (e.g. legacy UVD_CTX_INDEX / MMHUB register)
    restore();
    st.userIb[14] = GARNET_JPEG5_PKTJ_ENCODE(0x0528u, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0);
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects unlisted / legacy register write in JPEG 5.0 IB");

    // Non-zero PKTJ reserved bits [23:18]
    restore();
    st.userIb[0] |= (1u << 19);
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects non-zero PKTJ reserved bits");

    // Missing engine stop at end of IB
    restore();
    st.userIbBytes -= 8u;
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects JPEG 5.0 IB missing engine stop");

    // Odd dword count
    restore();
    ok &= check(!amdgpu::jpeg5::validate_jpeg5_ib(st.userIb, st.userIbBytes / 4 - 1, maps),
                "kernel rejects odd-dword JPEG 5.0 IB");

    // Unmapped bitstream read VA
    restore();
    for (size_t i = 0; i < st.userIbBytes / 4; i += 2) {
        if ((st.userIb[i] & GARNET_JPEG5_PKTJ_REG_MASK) == GARNET_JPEG5_MM_LMI_RD_BAR_LO_1) {
            st.userIb[i + 1] = 0x900000u;
        }
    }
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects unmapped bitstream read BAR");

    // Unmapped output write VA
    restore();
    for (size_t i = 0; i < st.userIbBytes / 4; i += 2) {
        if ((st.userIb[i] & GARNET_JPEG5_PKTJ_REG_MASK) == GARNET_JPEG5_MM_LMI_WR_BAR_LO_1) {
            st.userIb[i + 1] = 0x90000000u;
        }
    }
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects unmapped output write BAR");

    // Tampered RB_RPTR poll ref_data mismatch against RB_WPTR
    restore();
    for (size_t i = 0; i < st.userIbBytes / 4; i += 2) {
        if ((st.userIb[i] & GARNET_JPEG5_PKTJ_REG_MASK) == GARNET_JPEG5_MM_RB_WPTR) {
            st.userIb[i + 1] += 4u;
        }
    }
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects RB_WPTR / RB_RPTR poll mismatch");

    // Mismatched tiling addrMode vs swizzleMode
    restore();
    for (size_t i = 0; i < st.userIbBytes / 4; i += 2) {
        if ((st.userIb[i] & GARNET_JPEG5_PKTJ_REG_MASK) == GARNET_JPEG5_MM_DEC_Y_TILING_1 ||
            (st.userIb[i] & GARNET_JPEG5_PKTJ_REG_MASK) == GARNET_JPEG5_MM_DEC_UV_TILING_1) {
            st.userIb[i + 1] = GARNET_JPEG5_SWIZZLE_4KB_2D;
        }
    }
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects linear addrMode paired with tiled swizzle");

    // Missing soft-reset sequence (corrupt initial soft reset value)
    restore();
    st.userIb[1] = 0u;
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects JPEG 5.0 IB missing soft-reset assert");

    return ok;
}

} // namespace

int main() {
    bool ok = true;
    ok &= testBootGateAndRingPackets();
    ok &= testKernelIbValidation();
    return ok ? 0 : 1;
}
