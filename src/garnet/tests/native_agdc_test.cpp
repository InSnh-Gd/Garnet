// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Behavioral host tests for GarnetAGDC wire builders (agdc_types.h),
// build-independent AppleGraphicsDeviceControl runtime resolution
// (native_agdc_pure.h), and publish flow sequencing (native_agdc_flow.h).

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "amd/native_agdc_flow.h"
#include "dcn/agdc_types.h"

namespace {

using namespace rdna4agdc;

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

struct SyntheticKmem {
    struct Seg {
        uint64_t base;
        std::vector<uint8_t> bytes;
    };
    std::vector<Seg> segs;

    uint8_t *alloc(uint64_t base, size_t len) {
        segs.push_back(Seg{base, std::vector<uint8_t>(len, 0u)});
        return segs.back().bytes.data();
    }

    const uint8_t *locate(uint64_t addr, size_t len) const {
        for (const auto &s : segs) {
            if (addr >= s.base && addr + len <= s.base + s.bytes.size()) {
                return s.bytes.data() + (addr - s.base);
            }
        }
        return nullptr;
    }

    uint8_t *locate_mut(uint64_t addr, size_t len) {
        for (auto &s : segs) {
            if (addr >= s.base && addr + len <= s.base + s.bytes.size()) {
                return s.bytes.data() + (addr - s.base);
            }
        }
        return nullptr;
    }

    bool ptr_ok(uint64_t addr) const { return kptr_ok(addr); }

    bool read_bytes(uint64_t addr, void *dst, size_t len) const {
        const uint8_t *p = locate(addr, len);
        if (!p || !dst) return false;
        std::memcpy(dst, p, len);
        return true;
    }

    bool read_u64(uint64_t addr, uint64_t *out) const {
        if ((addr & 7u) != 0u || !out) return false;
        return read_bytes(addr, out, sizeof(uint64_t));
    }

    void wr_u64(uint64_t addr, uint64_t v) {
        uint8_t *p = locate_mut(addr, sizeof(v));
        if (p) std::memcpy(p, &v, sizeof(v));
    }

    void wr_i32(uint64_t addr, int32_t v) {
        uint8_t *p = locate_mut(addr, sizeof(v));
        if (p) std::memcpy(p, &v, sizeof(v));
    }
};

struct FakeFlowEnv {
    std::vector<std::string> calls;
    bool latch = true;
    bool pub = false;
    bool targets = true;
    bool wrangl = true;
    uint64_t amc = 0xffffff8012001000ull;
    uint64_t pmc = 0xffffff8013002000ull;
    uint32_t checks = kPublished;
    uint32_t buildRc = kPublished;
    unsigned builds = 0u;

    bool latch_on() { calls.push_back("latch"); return latch; }
    bool published() { calls.push_back("published"); return pub; }
    uint64_t agdc_meta() { calls.push_back("agdc_meta"); return amc; }
    uint64_t pipe_meta() { calls.push_back("pipe_meta"); return pmc; }
    uint32_t class_checks(uint64_t) { calls.push_back("class_checks"); return checks; }
    bool have_targets() { calls.push_back("targets"); return targets; }
    bool wrangler() { calls.push_back("wrangler"); return wrangl; }
    uint32_t build(uint64_t) { calls.push_back("build"); ++builds; return buildRc; }
};

uint32_t stub_raster_cb(void *ctx, rdna4_agdc_raster *r) {
    if (!ctx || !r) return 0u;
    *r = *static_cast<const rdna4_agdc_raster *>(ctx);
    return 1u;
}

void test_wire_builders(Suite &s) {
    uint8_t vi[RDNA4_AGDC_VENDOR_INFO_LEN] {};
    s.check(rdna4_agdc_fill_vendor_info(vi, sizeof(vi)) == 0 &&
            rdna4_agdc_rd32(vi, 0x04u) == 0x444d41u &&
            rdna4_agdc_rd32(vi, 0x24u) == 0x1002u,
            "vendor info encodes AMD 0x1002");
    s.check(rdna4_agdc_fill_vendor_info(vi, sizeof(vi) - 4u) != 0,
            "vendor info rejects wrong buffer length");

    uint8_t cap[RDNA4_AGDC_GPU_CAP_LEN] {};
    const uint64_t fbs[2] = {0xffffff9000010000ull, 0xffffff9000020000ull};
    s.check(rdna4_agdc_fill_gpu_capability(cap, sizeof(cap), 0xffffff9000001000ull, fbs, 2u) == 0 &&
            rdna4_agdc_rd32(cap, 0x00u) == 0x6u &&
            rdna4_agdc_rd32(cap, 0x20u) == 2u &&
            rdna4_agdc_rd32(cap, 0x2cu) == 2u &&
            rdna4_agdc_rd32(cap, 0x30u) == 2u,
            "gpu capability legacy wrapper encodes endpoint bitmask and count");

    // 0x980 extended: single DP HDR10+DSC display + secondary HDMI SDR display (multi-SKU generic).
    rdna4_agdc_port_state ports[2] {};
    ports[0].valid              = 1u;
    ports[0].connected          = 1u;
    ports[0].is_dp              = 1u;
    ports[0].has_aux            = 1u;
    ports[0].has_ddc            = 1u;
    ports[0].dsc_supported      = 1u;
    ports[0].dsc_active         = 1u;
    ports[0].hdr_capable        = 1u;
    ports[0].hdr_active         = 1u;
    ports[0].sink_max_bpc       = 10u;
    ports[0].active_bpc         = 10u;
    ports[0].trained_link_rate  = 0x1eu; // HBR3
    ports[0].trained_lanes      = 4u;
    ports[0].h_positive         = 1u;
    ports[0].v_positive         = 0u;
    ports[0].pixel_encoding     = 0x0001u; // RGB444
    ports[0].bits_per_component = 0x0004u; // 10bpc
    ports[0].colorimetry        = 0x0100u; // BT2020
    ports[0].dynamic_range      = 0x0002u; // HDR10
    ports[0].dsc_bpp_x16        = 128u;
    ports[0].dsc_slice_h        = 108u;
    ports[0].dsc_slice_w        = 960u;
    ports[0].max_pipes          = 4u;

    ports[1].valid              = 1u;
    ports[1].connected          = 1u;
    ports[1].is_dp              = 0u; // HDMI
    ports[1].has_aux            = 0u;
    ports[1].has_ddc            = 1u;
    ports[1].h_positive         = 1u;
    ports[1].v_positive         = 1u;
    ports[1].pixel_encoding     = 0x0001u;
    ports[1].bits_per_component = 0x0002u; // 8bpc
    ports[1].colorimetry        = 0x0002u; // sRGB
    ports[1].dynamic_range      = 0x0001u; // SDR

    s.check(rdna4_agdc_fill_gpu_capability_ex(cap, sizeof(cap), 0xffffff9000001000ull, fbs, ports, 2u, 4u) == 0 &&
            rdna4_agdc_rd64(cap, 0x00u) == 0x6ull && // ports 1 and 2
            rdna4_agdc_rd64(cap, 0x08u) == 0x0ull && // mstPorts
            rdna4_agdc_rd64(cap, 0x10u) == 0x6ull && // ddcPorts (DP+HDMI)
            rdna4_agdc_rd64(cap, 0x18u) == 0x2ull && // auxPorts (DP port 1 only)
            rdna4_agdc_rd32(cap, 0x20u) == 1u &&     // dviStreams (HDMI port 2)
            rdna4_agdc_rd32(cap, 0x24u) == 1u &&     // dpStreams (DP port 1)
            rdna4_agdc_rd32(cap, 0x28u) == 0u &&     // mstStreams
            rdna4_agdc_rd32(cap, 0x2cu) == 4u &&     // maxStreams
            rdna4_agdc_rd32(cap, 0x30u) == 2u,       // numFBs
            "0x980 encodes live DP+HDMI streams, AUX/DDC port masks, and maxStreams");

    // 0x980 single DP-only display reports dp:1 dvi:0 aux:0x2 ddc:0x2 max:4.
    s.check(rdna4_agdc_fill_gpu_capability_ex(cap, sizeof(cap), 0xffffff9000001000ull, fbs, ports, 1u, 4u) == 0 &&
            rdna4_agdc_rd64(cap, 0x00u) == 0x2ull &&
            rdna4_agdc_rd64(cap, 0x18u) == 0x2ull &&
            rdna4_agdc_rd32(cap, 0x20u) == 0u &&
            rdna4_agdc_rd32(cap, 0x24u) == 1u &&
            rdna4_agdc_rd32(cap, 0x2cu) == 4u,
            "0x980 single DP display reports dp:1 dvi:0 aux:port1 max:4");

    // 0x980 kernel-pointer UID filter: only root (0) and WindowServer (88) receive raw kptrs,
    // and zeroed pci/fbs preserve port masks, stream counts, and maxStreams cleanly.
    s.check(rdna4_agdc_caller_sees_kptrs(0u) != 0 &&
            rdna4_agdc_caller_sees_kptrs(88u) != 0 &&
            rdna4_agdc_caller_sees_kptrs(1u) == 0 &&
            rdna4_agdc_caller_sees_kptrs(501u) == 0 &&
            rdna4_agdc_caller_sees_kptrs(0xffffffffu) == 0,
            "0x980 UID filter allows only root (0) and WindowServer (88)");
    const uint64_t zeroFbs[2] = {0ull, 0ull};
    s.check(rdna4_agdc_fill_gpu_capability_ex(cap, sizeof(cap), 0ull, zeroFbs, ports, 2u, 4u) == 0 &&
            rdna4_agdc_rd64(cap, 0x00u) == 0x6ull &&
            rdna4_agdc_rd64(cap, 0x10u) == 0x6ull &&
            rdna4_agdc_rd64(cap, 0x18u) == 0x2ull &&
            rdna4_agdc_rd32(cap, 0x20u) == 1u &&
            rdna4_agdc_rd32(cap, 0x24u) == 1u &&
            rdna4_agdc_rd32(cap, 0x2cu) == 4u &&
            rdna4_agdc_rd32(cap, 0x30u) == 2u &&
            rdna4_agdc_rd64(cap, 0x34u) == 0ull &&
            rdna4_agdc_rd64(cap, 0x3cu) == 0ull &&
            rdna4_agdc_rd64(cap, 0x44u) == 0ull,
            "0x980 with zeroed pci/fbs preserves port masks and stream counts without leaking kptrs");

    // 0x921 link config: live timing, associated port/stream, flags, polarity, HDR10 color/bpc, DSC.
    rdna4_agdc_raster liveR {2560u, 1440u, 2720u, 1525u, 48u, 32u, 3u, 5u, 597180000ull};
    rdna4_agdc_timing lt {};
    rdna4_agdc_link_timing(2560u, 1440u, &stub_raster_cb, &liveR, &lt);
    uint8_t lc[RDNA4_AGDC_LINK_CONFIG_LEN] {};
    s.check(lt.live == 1u && lt.h_blank == 160u && lt.v_blank == 85u &&
            rdna4_agdc_fill_link_config_ex(lc, sizeof(lc), 0u, &lt, &ports[0]) == 0 &&
            rdna4_agdc_rd32(lc, 0x00u) == 0u &&
            rdna4_agdc_rd32(lc, 0x04u) == 0xffffffffu &&
            rdna4_agdc_rd64(lc, 0x08u) == (RDNA4_AGDC_LINK_FLAG_ONLINE | RDNA4_AGDC_LINK_FLAG_MAY_GROUP | RDNA4_AGDC_LINK_FLAG_ASSOC) &&
            rdna4_agdc_rd32(lc, 0x24u) == 1u &&
            rdna4_agdc_rd32(lc, 0x44u) == 2560u && rdna4_agdc_rd32(lc, 0x54u) == 1440u &&
            rdna4_agdc_rd32(lc, 0x74u) == 1u && rdna4_agdc_rd32(lc, 0x7cu) == 0u &&
            rdna4_agdc_rd32(lc, 0x84u) == 1u &&
            rdna4_agdc_rd16(lc, 0x8cu) == 0x0001u && // RGB444
            rdna4_agdc_rd16(lc, 0x8eu) == 0x0004u && // 10bpc
            rdna4_agdc_rd16(lc, 0x90u) == 0x0100u && // BT2020
            rdna4_agdc_rd16(lc, 0x92u) == 0x0002u && // HDR10
            rdna4_agdc_rd16(lc, 0x94u) == 128u &&    // DSC bpp_x16
            rdna4_agdc_rd32(lc, 0xa4u) == 1u &&      // address.port = 1
            rdna4_agdc_rd32(lc, 0xa8u) == 0u &&      // address.stream = 0
            rdna4_agdc_rd32(lc, 0xacu) == RDNA4_AGDC_STREAM_ENABLED,
            "0x921 encodes associated DP HDR10/10bpc/BT2020/DSC stream and flags");

    // 0x921 secondary FB (index 1 -> port 2, SDR 8bpc) and disconnected FB (stream Released, unassociated).
    s.check(rdna4_agdc_fill_link_config_ex(lc, sizeof(lc), 1u, &lt, &ports[1]) == 0 &&
            rdna4_agdc_rd32(lc, 0x00u) == 1u &&
            rdna4_agdc_rd16(lc, 0x8eu) == 0x0002u &&
            rdna4_agdc_rd16(lc, 0x90u) == 0x0002u &&
            rdna4_agdc_rd16(lc, 0x92u) == 0x0001u &&
            rdna4_agdc_rd32(lc, 0xa4u) == 2u &&
            rdna4_agdc_rd32(lc, 0xacu) == RDNA4_AGDC_STREAM_ENABLED,
            "0x921 preserves secondary fbIndex, port 2, and SDR 8bpc colorimetry");

    rdna4_agdc_port_state disconn = ports[0];
    disconn.connected = 0u;
    s.check(rdna4_agdc_fill_link_config_ex(lc, sizeof(lc), 0u, &lt, &disconn) == 0 &&
            rdna4_agdc_rd64(lc, 0x08u) == RDNA4_AGDC_LINK_FLAG_MAY_GROUP &&
            rdna4_agdc_rd32(lc, 0xa4u) == 0u &&
            rdna4_agdc_rd32(lc, 0xacu) == RDNA4_AGDC_STREAM_RELEASED,
            "0x921 reports unassociated/Released when display is disconnected");

    // 0x0941 port capabilities: DP HBR3+DSC+HDR10 (port 1), HDMI SDR (port 2), aggregate (port 0), out-of-range (port 3).
    uint8_t pcaps[RDNA4_AGDC_PORT_CAPS_LEN] {};
    const uint32_t dpExpectedFeats = RDNA4_AGDC_PORT_FEAT_DP_BASE | RDNA4_AGDC_PORT_FEAT_HBR3 |
                                     RDNA4_AGDC_PORT_FEAT_HBR2 | RDNA4_AGDC_PORT_FEAT_DSC |
                                     RDNA4_AGDC_PORT_FEAT_HDR;
    s.check(rdna4_agdc_fill_port_caps(pcaps, sizeof(pcaps), 1u, ports, 2u) == 0 &&
            rdna4_agdc_rd32(pcaps, 0x00u) == 1u &&
            rdna4_agdc_rd32(pcaps, 0x08u) == dpExpectedFeats &&
            rdna4_agdc_rd32(pcaps, 0x0cu) == RDNA4_AGDC_PORT_ENC_RGB444,
            "0x0941 port 1 reports DP HBR3+DSC+HDR features and RGB444 encoding");
    s.check(rdna4_agdc_fill_port_caps(pcaps, sizeof(pcaps), 2u, ports, 2u) == 0 &&
            rdna4_agdc_rd32(pcaps, 0x00u) == 2u &&
            rdna4_agdc_rd32(pcaps, 0x08u) == 0u &&
            rdna4_agdc_rd32(pcaps, 0x0cu) == RDNA4_AGDC_PORT_ENC_RGB444,
            "0x0941 port 2 HDMI SDR reports zero DP/HDR features and RGB444 encoding");
    s.check(rdna4_agdc_fill_port_caps(pcaps, sizeof(pcaps), 0u, ports, 2u) == 0 &&
            rdna4_agdc_rd32(pcaps, 0x00u) == 0u &&
            rdna4_agdc_rd32(pcaps, 0x08u) == dpExpectedFeats &&
            rdna4_agdc_rd32(pcaps, 0x0cu) == RDNA4_AGDC_PORT_ENC_RGB444,
            "0x0941 port 0 aggregates features across all active ports");
    s.check(rdna4_agdc_fill_port_caps(pcaps, sizeof(pcaps), 3u, ports, 2u) == 2,
            "0x0941 rejects out-of-range port with not-found code 2");
    s.check(rdna4_agdc_fill_port_caps(pcaps, sizeof(pcaps) - 4u, 0u, ports, 2u) == 1,
            "0x0941 rejects wrong buffer length with bad-arg code 1");

    uint8_t pc[RDNA4_AGDC_PIPELINE_CAPS_LEN] {};
    rdna4_le32(pc, 0x04u, RDNA4_AGDC_IB_TYPE);
    s.check(rdna4_agdc_fill_pipeline_caps(pc, sizeof(pc), 2560u, 1440u) == 0 &&
            rdna4_agdc_rd32(pc, 0x18u) == 1440u && rdna4_agdc_rd32(pc, 0x1cu) == 2560u,
            "pipeline caps fills IB dimensions");
    rdna4_le32(pc, 0x04u, RDNA4_AGDC_SCALER_TYPE);
    s.check(rdna4_agdc_fill_pipeline_caps(pc, sizeof(pc), 3840u, 2160u) == 0 &&
            rdna4_agdc_rd32(pc, 0x0cu) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS &&
            rdna4_agdc_rd32(pc, 0x30u) == 2160u && rdna4_agdc_rd32(pc, 0x34u) == 3840u &&
            rdna4_agdc_rd32(pc, 0x38u) == 2160u && rdna4_agdc_rd32(pc, 0x3cu) == 3840u &&
            rdna4_agdc_rd32(pc, 0x40u) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS &&
            rdna4_agdc_rd32(pc, 0x1b8u) == 2160u && rdna4_agdc_rd32(pc, 0x1bcu) == 3840u &&
            rdna4_agdc_rd32(pc, 0x1c0u) == 2160u && rdna4_agdc_rd32(pc, 0x1c4u) == 3840u &&
            rdna4_agdc_rd32(pc, 0x1c8u) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS,
            "pipeline caps fills ARGB/BGRA/l10r/RGhA masks and strict 1:1 [h,w,h,w] bounds");
    rdna4_le32(pc, 0x04u, RDNA4_AGDC_SCALER_TYPE);
    s.check(rdna4_agdc_fill_pipeline_caps(pc, sizeof(pc), 6016u, 3384u) == 0 &&
            rdna4_agdc_rd32(pc, 0x30u) == 3384u && rdna4_agdc_rd32(pc, 0x34u) == 6016u &&
            rdna4_agdc_rd32(pc, 0x38u) == 3384u && rdna4_agdc_rd32(pc, 0x3cu) == 6016u &&
            rdna4_agdc_rd32(pc, 0x1b8u) == 3384u && rdna4_agdc_rd32(pc, 0x1bcu) == 6016u &&
            rdna4_agdc_rd32(pc, 0x1c0u) == 3384u && rdna4_agdc_rd32(pc, 0x1c4u) == 6016u,
            "pipeline caps tracks 6K panel timing strictly 1:1 without hardcoded caps or downscale");
    rdna4_le32(pc, 0x04u, RDNA4_AGDC_SCALER_TYPE);
    s.check(rdna4_agdc_fill_pipeline_caps(pc, sizeof(pc), 5120u, 2160u) == 0 &&
            rdna4_agdc_rd32(pc, 0x30u) == 2160u && rdna4_agdc_rd32(pc, 0x34u) == 5120u &&
            rdna4_agdc_rd32(pc, 0x38u) == 2160u && rdna4_agdc_rd32(pc, 0x3cu) == 5120u &&
            rdna4_agdc_rd32(pc, 0x1b8u) == 2160u && rdna4_agdc_rd32(pc, 0x1bcu) == 5120u &&
            rdna4_agdc_rd32(pc, 0x1c0u) == 2160u && rdna4_agdc_rd32(pc, 0x1c4u) == 5120u,
            "pipeline caps tracks 5K/ultrawide panel timing strictly 1:1 without downscale");
    rdna4_le32(pc, 0x04u, RDNA4_AGDC_GAMMA_TYPE);
    s.check(rdna4_agdc_fill_pipeline_caps(pc, sizeof(pc), 1920u, 1080u) == 0 &&
            rdna4_agdc_rd32(pc, 0x08u) == 1u &&
            rdna4_agdc_rd32(pc, 0x0cu) == RDNA4_AGDC_GAMMA_FLAG_FLAT_ONLY &&
            rdna4_agdc_rd64(pc, 0x10u) == RDNA4_AGDC_GAMMA_PLANE_MASK &&
            rdna4_agdc_rd32(pc, 0x18u) == RDNA4_AGDC_IB_LATENCY &&
            rdna4_agdc_rd32(pc, 0x1cu) == RDNA4_AGDC_GAMMA_LUT_16BIT &&
            rdna4_agdc_rd32(pc, 0x20u) == 1u &&
            rdna4_agdc_rd64(pc, 0x24u) == 0ull &&
            rdna4_agdc_rd32(pc, 0x2cu) == 0u &&
            rdna4_agdc_rd32(pc, 0x30u) == RDNA4_AGDC_IB_LATENCY &&
            rdna4_agdc_rd64(pc, 0x34u) == RDNA4_AGDC_GAMMA_ENTRY_COUNT,
            "pipeline caps fills GammaArray entry (ConfigurationID=0, MaximumSize=256, flat-only flags) for CoreDisplay/IOPresentment");
    // Verify IOPresentment/CoreDisplay IsEOTFSupportedInHW monotonicity contract:
    // AGDCFlagsToIOPresentment preserves flags & 0x803fffff; non-zero flags within 0x1f000
    // disable CoreDisplay's 0-flag wildcard and reject every non-constant transfer curve
    // (strictly increasing 0x9000, non-decreasing 0x8000, strictly decreasing 0x12000,
    // non-increasing/non-monotonic 0x10000) plus atomic updates (bit 2 = 0x4).
    const uint32_t gammaFlagsIop = rdna4_agdc_rd32(pc, 0x0cu) & 0x803fffffu;
    s.check((gammaFlagsIop & 0x4u) == 0u &&
            (gammaFlagsIop & 0x1f000u) != 0u &&
            (gammaFlagsIop & 0x9000u) == 0u &&
            (gammaFlagsIop & 0x8000u) == 0u &&
            (gammaFlagsIop & 0x12000u) == 0u &&
            (gammaFlagsIop & 0x10000u) == 0u,
            "GammaArray flags reject non-constant EOTF/PQ curves (unscaled 1:1 HDR10 stays on GPU PQ) and atomic updates");

    // Verify the WindowServer-owned EOTF invariant (FLAT_ONLY GammaArray + zeroed CSC/Degamma/Cursor)
    // holds uniformly across representative 1:1 and scaled panel geometries and pixel-format gates.
    const uint32_t gammaGeoms[][2] = {
        { 1920u, 1080u },
        { 2560u, 1440u },
        { 3840u, 2160u },
        { 5120u, 2880u },
        { 6016u, 3384u },
    };
    const uint32_t fmtMasks[] = {
        RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8,
        RDNA4_AGDC_PLANE0_PIXEL_FORMATS_10BPC,
        RDNA4_AGDC_PLANE0_PIXEL_FORMATS,
    };
    bool gammaInvariantOk = true;
    for (const auto &g : gammaGeoms) {
        for (uint32_t fmts : fmtMasks) {
            rdna4_le32(pc, 0x04u, RDNA4_AGDC_GAMMA_TYPE);
            gammaInvariantOk &=
                (rdna4_agdc_fill_pipeline_caps_ex(pc, sizeof(pc), g[0], g[1], fmts) == 0) &&
                (rdna4_agdc_rd32(pc, 0x08u) == 1u) &&
                (rdna4_agdc_rd32(pc, 0x0cu) == RDNA4_AGDC_GAMMA_FLAG_FLAT_ONLY) &&
                (rdna4_agdc_rd64(pc, 0x24u) == 0ull) &&
                (rdna4_agdc_rd64(pc, 0x34u) == RDNA4_AGDC_GAMMA_ENTRY_COUNT);
            for (uint32_t zeroType : { 0x1u, 0x4u, RDNA4_AGDC_CURSOR_TYPE }) {
                rdna4_le32(pc, 0x04u, zeroType);
                gammaInvariantOk &=
                    (rdna4_agdc_fill_pipeline_caps_ex(pc, sizeof(pc), g[0], g[1], fmts) == 0) &&
                    (rdna4_agdc_rd32(pc, 0x08u) == 0u) &&
                    (rdna4_agdc_rd32(pc, 0x0cu) == 0u);
            }
        }
    }
    s.check(gammaInvariantOk,
            "GammaArray FLAT_ONLY and zeroed CSC/Degamma/Cursor invariants hold across 1080p..6K and all format gates");

    // CursorArray (0x8000), CSC (0x1), and Degamma (0x4) remain untouched (zeroed) by rdna4_agdc_fill_pipeline_caps.
    rdna4_le32(pc, 0x04u, RDNA4_AGDC_CURSOR_TYPE);
    s.check(rdna4_agdc_fill_pipeline_caps(pc, sizeof(pc), 2560u, 1440u) == 0 &&
            rdna4_agdc_rd32(pc, 0x04u) == 0u &&
            rdna4_agdc_rd32(pc, 0x08u) == 0u &&
            rdna4_agdc_rd32(pc, 0x0cu) == 0u &&
            rdna4_agdc_rd32(pc, 0x20u) == 0u &&
            rdna4_agdc_rd32(pc, 0x24u) == 0u,
            "pipeline caps leaves CursorArray 0x8000 untouched (zeroed)");
    rdna4_le32(pc, 0x04u, 0x1u);
    s.check(rdna4_agdc_fill_pipeline_caps(pc, sizeof(pc), 1920u, 1080u) == 0 &&
            rdna4_agdc_rd32(pc, 0x08u) == 0u,
            "pipeline caps leaves CSC 0x1 untouched");
    rdna4_le32(pc, 0x04u, 0x4u);
    s.check(rdna4_agdc_fill_pipeline_caps(pc, sizeof(pc), 1920u, 1080u) == 0 &&
            rdna4_agdc_rd32(pc, 0x08u) == 0u,
            "pipeline caps leaves Degamma 0x4 untouched");

    // RGhA gating policy: primary 10-bpc/HDR Metal-backed advertises 0x01070007u;
    // secondary displays, 8-bpc SDR displays, and Safe-Metal/unbound paths omit 'RGhA'.
    rdna4_agdc_port_state psPrimaryHdr {};
    psPrimaryHdr.valid = 1u;
    psPrimaryHdr.hdr_capable = 1u;
    psPrimaryHdr.active_bpc = 10u;
    psPrimaryHdr.bits_per_component = 0x0004u;
    psPrimaryHdr.desktop_metal_backed = 1u;
    s.check(rdna4_agdc_plane0_pixel_formats(1, &psPrimaryHdr) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS,
            "primary 10-bpc/HDR Metal-backed advertises ARGB|BGRA|l10r|RGhA (0x01070007)");

    rdna4_agdc_port_state psPrimarySdr8 {};
    psPrimarySdr8.valid = 1u;
    psPrimarySdr8.active_bpc = 8u;
    psPrimarySdr8.bits_per_component = 0x0002u;
    psPrimarySdr8.desktop_metal_backed = 1u;
    s.check(rdna4_agdc_plane0_pixel_formats(1, &psPrimarySdr8) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8 &&
            (rdna4_agdc_plane0_pixel_formats(1, &psPrimarySdr8) & RDNA4_AGDC_FMT_RGHA) == 0u,
            "primary 8-bpc SDR omits RGhA and l10r");

    rdna4_agdc_port_state psPrimarySafeMetal = psPrimaryHdr;
    psPrimarySafeMetal.desktop_metal_backed = 0u;
    s.check(rdna4_agdc_plane0_pixel_formats(1, &psPrimarySafeMetal) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_10BPC &&
            (rdna4_agdc_plane0_pixel_formats(1, &psPrimarySafeMetal) & RDNA4_AGDC_FMT_RGHA) == 0u,
            "primary Safe-Metal omits RGhA while keeping 10-bit l10r");

    s.check(rdna4_agdc_plane0_pixel_formats(0, &psPrimaryHdr) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_10BPC &&
            (rdna4_agdc_plane0_pixel_formats(0, &psPrimaryHdr) & RDNA4_AGDC_FMT_RGHA) == 0u &&
            rdna4_agdc_plane0_pixel_formats(0, &psPrimarySdr8) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8 &&
            rdna4_agdc_plane0_pixel_formats(1, nullptr) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8,
            "secondary displays and uninitialized primary state omit RGhA");

    rdna4_le32(pc, 0x04u, RDNA4_AGDC_SCALER_TYPE);
    s.check(rdna4_agdc_fill_pipeline_caps_ex(pc, sizeof(pc), 1920u, 1080u,
                                            RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8) == 0 &&
            rdna4_agdc_rd32(pc, 0x0cu) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8 &&
            rdna4_agdc_rd32(pc, 0x40u) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8 &&
            rdna4_agdc_rd32(pc, 0x1c8u) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8 &&
            rdna4_agdc_rd32(pc, 0x30u) == 1080u && rdna4_agdc_rd32(pc, 0x34u) == 1920u &&
            rdna4_agdc_rd32(pc, 0x1b8u) == 1080u && rdna4_agdc_rd32(pc, 0x1bcu) == 1920u,
            "pipeline_caps_ex propagates gated pixel_formats mask across Plane 0 and Up/Downscaler 1:1");
}

void test_dynamic_runtime_resolution(Suite &s) {
    SyntheticKmem mem;
    constexpr uint64_t kTextBase = 0xffffff8020000000ull;
    constexpr uint64_t kDataBase = 0xffffff8020100000ull;
    constexpr uint64_t kKpiBase  = 0xffffff8022000000ull;
    mem.alloc(kTextBase, 0x2000u);
    mem.alloc(kDataBase, 0x4000u);
    mem.alloc(kKpiBase,  0x1000u);

    const uint64_t mcAddr      = kDataBase + 0x100u;
    const uint64_t metaVt      = kDataBase + 0x200u;
    const uint64_t kallocView  = kDataBase + 0x300u;
    const uint64_t vtStart     = kDataBase + 0x800u; // two zero header u64s, then slot 0 at +16
    const uint64_t vtSlot0     = vtStart + 16u;

    const uint64_t ioSvcC2     = kKpiBase + 0x100u;
    const uint64_t ioSvcD2     = kKpiBase + 0x200u;
    const uint64_t kallocNewFn = kKpiBase + 0x300u;
    const uint64_t kallocDelFn = kKpiBase + 0x400u;
    const uint64_t pureVirtFn  = kKpiBase + 0x500u; // > kAgdcTextSpanMax from allocFn

    const uint64_t mvt0Fn      = kTextBase + 0x100u;
    const uint64_t mvt1Fn      = kTextBase + 0x500u;
    const uint64_t allocFn     = kTextBase + 0x120u;
    const uint64_t getMetaFn   = kTextBase + 0x140u;
    const uint64_t ctorFn      = kTextBase + 0x160u;
    const uint64_t d2Fn        = kTextBase + 0x190u;
    const uint64_t opNewFn     = kTextBase + 0x1b0u;
    const uint64_t opDelFn     = kTextBase + 0x1d0u;
    const uint64_t ud2D1Fn     = kTextBase + 0x210u;
    const uint64_t ud2D0Fn     = kTextBase + 0x220u;
    const uint64_t memberFn    = kTextBase + 0x240u;

    // MetaClass object -> MetaClass vtable.
    mem.wr_u64(mcAddr, metaVt);
    mem.wr_u64(metaVt + 0u * 8u, mvt0Fn);
    mem.wr_u64(metaVt + 1u * 8u, mvt1Fn);
    mem.wr_u64(metaVt + kMetaAllocSlot * 8u, allocFn);

    // allocFn: push rbp; mov rbp, rsp; xor eax, eax; pop rbp; ret
    const uint8_t allocCode[8] = {0x55, 0x48, 0x89, 0xe5, 0x31, 0xc0, 0x5d, 0xc3};
    std::memcpy(mem.locate_mut(allocFn, 8), allocCode, 8);

    // getMetaClass: push rbp; mov rbp, rsp; lea rax, [rip+disp]; pop rbp; ret
    const uint8_t preGetMeta[7] = {0x55, 0x48, 0x89, 0xe5, 0x48, 0x8d, 0x05};
    std::memcpy(mem.locate_mut(getMetaFn, 7), preGetMeta, 7);
    mem.wr_i32(getMetaFn + 7, static_cast<int32_t>(static_cast<int64_t>(mcAddr) - static_cast<int64_t>(getMetaFn + 11)));
    *mem.locate_mut(getMetaFn + 11, 1) = 0x5du;
    *mem.locate_mut(getMetaFn + 12, 1) = 0xc3u;

    // C2(const OSMetaClass *): calls ioSvcC2, loads vtSlot0, stores vptr.
    const uint8_t preC2[10]  = {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89, 0xfb, 0xe8};
    const uint8_t midC2[3]   = {0x48, 0x8d, 0x05};
    const uint8_t postC2[10] = {0x48, 0x89, 0x03, 0x48, 0x83, 0xc4, 0x08, 0x5b, 0x5d, 0xc3};
    std::memcpy(mem.locate_mut(ctorFn, 10), preC2, 10);
    mem.wr_i32(ctorFn + 10, static_cast<int32_t>(static_cast<int64_t>(ioSvcC2) - static_cast<int64_t>(ctorFn + 14)));
    std::memcpy(mem.locate_mut(ctorFn + 14, 3), midC2, 3);
    mem.wr_i32(ctorFn + 17, static_cast<int32_t>(static_cast<int64_t>(vtSlot0) - static_cast<int64_t>(ctorFn + 21)));
    std::memcpy(mem.locate_mut(ctorFn + 21, 10), postC2, 10);

    // D2: tail-jumps to ioSvcD2.
    const uint8_t preD2[6] = {0x55, 0x48, 0x89, 0xe5, 0x5d, 0xe9};
    std::memcpy(mem.locate_mut(d2Fn, 6), preD2, 6);
    mem.wr_i32(d2Fn + 6, static_cast<int32_t>(static_cast<int64_t>(ioSvcD2) - static_cast<int64_t>(d2Fn + 10)));

    // operator new(size_t): loads kallocView, tail-jumps to kallocNewFn.
    const uint8_t preNew[10] = {0x55, 0x48, 0x89, 0xe5, 0x48, 0x89, 0xfe, 0x48, 0x8d, 0x3d};
    std::memcpy(mem.locate_mut(opNewFn, 10), preNew, 10);
    mem.wr_i32(opNewFn + 10, static_cast<int32_t>(static_cast<int64_t>(kallocView) - static_cast<int64_t>(opNewFn + 14)));
    *mem.locate_mut(opNewFn + 14, 1) = 0x5du;
    *mem.locate_mut(opNewFn + 15, 1) = 0xe9u;
    mem.wr_i32(opNewFn + 16, static_cast<int32_t>(static_cast<int64_t>(kallocNewFn) - static_cast<int64_t>(opNewFn + 20)));

    // operator delete(void *, size_t): loads kallocView, tail-jumps to kallocDelFn.
    const uint8_t preDel[13] = {0x55, 0x48, 0x89, 0xe5, 0x48, 0x89, 0xf2, 0x48, 0x89, 0xfe, 0x48, 0x8d, 0x3d};
    std::memcpy(mem.locate_mut(opDelFn, 13), preDel, 13);
    mem.wr_i32(opDelFn + 13, static_cast<int32_t>(static_cast<int64_t>(kallocView) - static_cast<int64_t>(opDelFn + 17)));
    *mem.locate_mut(opDelFn + 17, 1) = 0x5du;
    *mem.locate_mut(opDelFn + 18, 1) = 0xe9u;
    mem.wr_i32(opDelFn + 19, static_cast<int32_t>(static_cast<int64_t>(kallocDelFn) - static_cast<int64_t>(opDelFn + 23)));

    // ud2 destructors in slots 0 and 1.
    const uint8_t ud2Code[6] = {0x55, 0x48, 0x89, 0xe5, 0x0f, 0x0b};
    std::memcpy(mem.locate_mut(ud2D1Fn, 6), ud2Code, 6);
    std::memcpy(mem.locate_mut(ud2D0Fn, 6), ud2Code, 6);

    // Populate AGDC vtable slots.
    for (unsigned i = 0; i < kAgdcVtSlots; ++i) {
        mem.wr_u64(vtSlot0 + i * 8u, memberFn);
    }
    mem.wr_u64(vtSlot0 + 0u * 8u,   ud2D1Fn);
    mem.wr_u64(vtSlot0 + 1u * 8u,   ud2D0Fn);
    mem.wr_u64(vtSlot0 + 7u * 8u,   getMetaFn);
    mem.wr_u64(vtSlot0 + 266u * 8u, pureVirtFn);
    mem.wr_u64(vtSlot0 + kAgdcVtSlots * 8u, 0ull);

    const AgdcResolved ok = resolve_agdc_runtime(mem, mcAddr, kAgdcClassSize, ioSvcC2, ioSvcD2);
    s.check(ok.status == kPublished && ok.vtable == vtSlot0 && ok.opNew == opNewFn &&
            ok.ctorMeta == ctorFn && ok.d2 == d2Fn && ok.opDelete == opDelFn &&
            ok.getMetaClass == getMetaFn && ok.kallocView == kallocView,
            "resolve_agdc_runtime resolves all AGDC entrypoints dynamically");

    s.check(resolve_agdc_runtime(mem, mcAddr, kAgdcClassSize + 8u, ioSvcC2, ioSvcD2).status == kClassSize,
            "resolve_agdc_runtime fails closed on class size mismatch");

    mem.wr_u64(vtSlot0 + kAgdcVtSlots * 8u, memberFn);
    s.check(resolve_agdc_runtime(mem, mcAddr, kAgdcClassSize, ioSvcC2, ioSvcD2).status == kVtable,
            "resolve_agdc_runtime fails closed on non-null vtable terminator");
    mem.wr_u64(vtSlot0 + kAgdcVtSlots * 8u, 0ull);
}

void test_native_flow_ordering(Suite &s) {
    {
        FakeFlowEnv e;
        s.check(native_flow(e, 2ull) == kBadArg && e.calls.empty(),
                "native_flow rejects out-of-range arg before lookups");
    }
    {
        FakeFlowEnv e;
        s.check(native_flow(e, 0ull) == kPublished && e.calls.empty() && e.builds == 0u,
                "native_flow(0) reads state without publishing");
    }
    {
        FakeFlowEnv e;
        e.pmc = 0ull;
        s.check(native_flow(e, 1ull) == kNoFamily && e.builds == 0u,
                "native_flow reports kNoFamily when IOAccelDisplayPipe not yet resident");
    }
    {
        FakeFlowEnv e;
        s.check(native_flow(e, 1ull) == kPublished && e.builds == 1u,
                "native_flow(1) publishes once when all checks pass");
    }
    s.check(fb_name_ok("AMDGarnetPrimaryFramebuffer") &&
            fb_name_ok("GarnetPrimaryFramebuffer") &&
            !fb_name_ok("IONDRVFramebuffer"),
            "fb_name_ok admits only Garnet primary framebuffer classes");
}

void test_multidisplay_hotplug_and_format_transitions(Suite &s) {
    // End-to-end multi-display hotplug & state-transition simulation across diverse geometries:
    // primary 10-bpc DP -> secondary 8-bpc HDMI plug -> secondary 10-bpc modeset ->
    // primary HDR toggle -> Safe-Metal fallback -> secondary unplug -> primary 8-bpc downgrade.
    const uint32_t geoms[][2] = {
        { 1920u, 1080u },
        { 2560u, 1440u },
        { 3840u, 2160u },
        { 5120u, 2880u },
    };

    auto verify_scaler_caps = [&](uint32_t w, uint32_t h, uint32_t wantFmts) -> bool {
        uint8_t pc[RDNA4_AGDC_PIPELINE_CAPS_LEN] {};
        rdna4_le32(pc, 0x04u, RDNA4_AGDC_SCALER_TYPE);
        if (rdna4_agdc_fill_pipeline_caps_ex(pc, sizeof(pc), w, h, wantFmts) != 0) return false;
        return rdna4_agdc_rd32(pc, 0x0cu) == wantFmts &&
               rdna4_agdc_rd32(pc, 0x30u) == h && rdna4_agdc_rd32(pc, 0x34u) == w &&
               rdna4_agdc_rd32(pc, 0x38u) == h && rdna4_agdc_rd32(pc, 0x3cu) == w &&
               rdna4_agdc_rd32(pc, 0x40u) == wantFmts &&
               rdna4_agdc_rd32(pc, 0x1b8u) == h && rdna4_agdc_rd32(pc, 0x1bcu) == w &&
               rdna4_agdc_rd32(pc, 0x1c0u) == h && rdna4_agdc_rd32(pc, 0x1c4u) == w &&
               rdna4_agdc_rd32(pc, 0x1c8u) == wantFmts;
    };

    rdna4_agdc_port_state pri {};
    pri.valid = 1u;
    pri.active_bpc = 10u;
    pri.bits_per_component = 0x0004u;
    pri.hdr_capable = 1u;
    pri.hdr_active = 0u;
    pri.desktop_metal_backed = 1u;

    rdna4_agdc_port_state sec {};

    // 1. Primary 10-bpc DP Metal-backed starts with full ARGB|BGRA|l10r|RGhA; secondary unplugged.
    const uint32_t fPri0 = rdna4_agdc_plane0_pixel_formats(1, &pri);
    const uint32_t fSec0 = rdna4_agdc_plane0_pixel_formats(0, &sec);
    s.check(fPri0 == RDNA4_AGDC_PLANE0_PIXEL_FORMATS &&
            fSec0 == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8 &&
            verify_scaler_caps(3840u, 2160u, fPri0),
            "sim step 1: primary 10-bpc DP advertises RGhA while unplugged secondary stays SDR8");

    // 2. Plug secondary 8-bpc HDMI (1920x1080): secondary omits RGhA and l10r; primary keeps full mask.
    sec.valid = 1u;
    sec.active_bpc = 8u;
    sec.bits_per_component = 0x0002u;
    sec.desktop_metal_backed = 1u;
    const uint32_t fSecPlug8 = rdna4_agdc_plane0_pixel_formats(0, &sec);
    s.check(fSecPlug8 == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8 &&
            (fSecPlug8 & RDNA4_AGDC_FMT_RGHA) == 0u &&
            verify_scaler_caps(1920u, 1080u, fSecPlug8) &&
            rdna4_agdc_plane0_pixel_formats(1, &pri) == RDNA4_AGDC_PLANE0_PIXEL_FORMATS,
            "sim step 2: secondary 8-bpc HDMI plug stays SDR8 with strict 1:1 1080p bounds");

    // 3. Modeset secondary to 10-bpc DP/HDMI (2560x1440): secondary gets l10r but NEVER RGhA.
    sec.active_bpc = 10u;
    sec.bits_per_component = 0x0004u;
    sec.hdr_capable = 1u;
    const uint32_t fSec10 = rdna4_agdc_plane0_pixel_formats(0, &sec);
    s.check(fSec10 == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_10BPC &&
            (fSec10 & RDNA4_AGDC_FMT_RGHA) == 0u &&
            verify_scaler_caps(2560u, 1440u, fSec10),
            "sim step 3: secondary 10-bpc modeset exposes l10r without RGhA and keeps 1:1 1440p bounds");

    // 4. Primary HDR toggle ON -> OFF while Metal-backed preserves full 10-bpc/RGhA and 1:1 bounds.
    pri.hdr_active = 1u;
    const uint32_t fPriHdrOn = rdna4_agdc_plane0_pixel_formats(1, &pri);
    pri.hdr_active = 0u;
    const uint32_t fPriHdrOff = rdna4_agdc_plane0_pixel_formats(1, &pri);
    s.check(fPriHdrOn == RDNA4_AGDC_PLANE0_PIXEL_FORMATS &&
            fPriHdrOff == RDNA4_AGDC_PLANE0_PIXEL_FORMATS &&
            verify_scaler_caps(5120u, 2880u, fPriHdrOn),
            "sim step 4: primary HDR toggle keeps full 10-bpc/RGhA and strict 1:1 5K bounds");

    // 5. Primary Safe-Metal fallback (desktop_metal_backed=0) drops RGhA immediately while keeping l10r.
    pri.hdr_active = 1u;
    pri.desktop_metal_backed = 0u;
    const uint32_t fPriSafe = rdna4_agdc_plane0_pixel_formats(1, &pri);
    s.check(fPriSafe == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_10BPC &&
            (fPriSafe & RDNA4_AGDC_FMT_RGHA) == 0u &&
            verify_scaler_caps(3840u, 2160u, fPriSafe),
            "sim step 5: Safe-Metal fallback strips RGhA on primary while keeping l10r");

    // 6. Secondary unplug (valid=0) reverts secondary to SDR8 (never RGhA).
    sec = rdna4_agdc_port_state {};
    const uint32_t fSecUnplug = rdna4_agdc_plane0_pixel_formats(0, &sec);
    s.check(fSecUnplug == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8 &&
            (fSecUnplug & RDNA4_AGDC_FMT_RGHA) == 0u,
            "sim step 6: secondary unplug reverts to SDR8 without RGhA");

    // 7. Primary 8-bpc SDR downgrade drops both RGhA and l10r even when Metal-backed across all geometries.
    pri.desktop_metal_backed = 1u;
    pri.active_bpc = 8u;
    pri.bits_per_component = 0x0002u;
    pri.hdr_capable = 0u;
    pri.hdr_active = 0u;
    const uint32_t fPriSdr8 = rdna4_agdc_plane0_pixel_formats(1, &pri);
    bool allGeomsOk = (fPriSdr8 == RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8) &&
                      ((fPriSdr8 & RDNA4_AGDC_FMT_RGHA) == 0u) &&
                      ((fPriSdr8 & RDNA4_AGDC_FMT_L10R) == 0u);
    for (const auto &g : geoms) {
        allGeomsOk &= verify_scaler_caps(g[0], g[1], fPriSdr8);
    }
    s.check(allGeomsOk,
            "sim step 7: primary 8-bpc downgrade strips RGhA/l10r and preserves 1:1 bounds across 1080p..5K");
}

void test_secondary_geometry_isolation(Suite &s) {
    // 1. Active secondary plane takes precedence over snapshot.
    const rdna4_agdc_sec_geom gActive = rdna4_agdc_resolve_secondary_geom(
        1, 3840u, 2160u, 1, 1920u, 1080u, 594000000ull, 4400u, 2250u);
    s.check(gActive.has_geom == 1u && gActive.w == 3840u && gActive.h == 2160u &&
            gActive.pixel_clock == 594000000ull && gActive.h_total == 4400u && gActive.v_total == 2250u,
            "secondary geom prefers active plane over snapshot");

    // 2. Transiently inactive plane with online nub snapshot preserves secondary geometry
    // (never falls back to primary's dimensions during mode switch teardown).
    const rdna4_agdc_sec_geom gSnap = rdna4_agdc_resolve_secondary_geom(
        0, 0u, 0u, 1, 1920u, 1080u, 148500000ull, 2200u, 1125u);
    s.check(gSnap.has_geom == 1u && gSnap.w == 1920u && gSnap.h == 1080u &&
            gSnap.pixel_clock == 148500000ull && gSnap.h_total == 2200u && gSnap.v_total == 1125u,
            "secondary geom falls back to online nub snapshot when plane is transiently inactive");

    rdna4_agdc_timing ltOnline {};
    rdna4_agdc_secondary_link_timing(&gSnap, &ltOnline);
    s.check(ltOnline.w == 1920u && ltOnline.h == 1080u &&
            ltOnline.h_blank == 280u && ltOnline.v_blank == 45u &&
            ltOnline.pixel_clock == 148500000ull,
            "secondary link timing preserves online snapshot width/height/blanking/pixclk");

    // Custom tight blanking clamps sync offsets cleanly inside h_blank/v_blank.
    const rdna4_agdc_sec_geom gTight = rdna4_agdc_resolve_secondary_geom(
        0, 0u, 0u, 1, 2560u, 1440u, 241500000ull, 2640u, 1481u);
    rdna4_agdc_timing ltTight {};
    rdna4_agdc_secondary_link_timing(&gTight, &ltTight);
    s.check(ltTight.w == 2560u && ltTight.h == 1440u &&
            ltTight.h_blank == 80u && ltTight.v_blank == 41u &&
            ltTight.h_sync_off + ltTight.h_sync_w <= ltTight.h_blank &&
            ltTight.v_sync_off + ltTight.v_sync_w <= ltTight.v_blank &&
            ltTight.pixel_clock == 241500000ull,
            "secondary link timing clamps sync parameters within reduced blanking");

    // 3. Offline secondary slot resolves to zero geometry (never primary's dimensions).
    const rdna4_agdc_sec_geom gOffline = rdna4_agdc_resolve_secondary_geom(
        0, 0u, 0u, 0, 0u, 0u, 0ull, 0u, 0u);
    s.check(gOffline.has_geom == 0u && gOffline.w == 0u && gOffline.h == 0u,
            "offline secondary slot reports has_geom=0 without leaking primary geometry");

    rdna4_agdc_timing ltOffline {};
    ltOffline.w = 2560u;
    ltOffline.h = 1600u;
    rdna4_agdc_secondary_link_timing(&gOffline, &ltOffline);
    rdna4_agdc_port_state psOff {};
    psOff.valid = 1u;
    psOff.connected = 0u;
    uint8_t lc[RDNA4_AGDC_LINK_CONFIG_LEN] {};
    s.check(ltOffline.w == 0u && ltOffline.h == 0u && ltOffline.pixel_clock == 0ull &&
            rdna4_agdc_fill_link_config_ex(lc, sizeof(lc), 1u, &ltOffline, &psOff) == 0 &&
            rdna4_agdc_rd32(lc, 0x44u) == 0u && rdna4_agdc_rd32(lc, 0x54u) == 0u &&
            rdna4_agdc_rd32(lc, 0xacu) == RDNA4_AGDC_STREAM_RELEASED,
            "offline secondary 0x921 link config zeroes dimensions and reports STREAM_RELEASED");

    // 4. Offline secondary 0x711 leaves IB and SCALER zeroed (count=0) while keeping GAMMA valid.
    uint8_t pc[RDNA4_AGDC_PIPELINE_CAPS_LEN] {};
    rdna4_le32(pc, 0x04u, RDNA4_AGDC_SCALER_TYPE);
    s.check(rdna4_agdc_fill_pipeline_caps_ex(pc, sizeof(pc), 0u, 0u, RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8) == 0 &&
            rdna4_agdc_rd32(pc, 0x08u) == 0u && rdna4_agdc_rd32(pc, 0x34u) == 0u && rdna4_agdc_rd32(pc, 0x30u) == 0u,
            "offline secondary 0x711 SCALER returns count=0 instead of primary bounds");

    rdna4_le32(pc, 0x04u, RDNA4_AGDC_IB_TYPE);
    s.check(rdna4_agdc_fill_pipeline_caps_ex(pc, sizeof(pc), 0u, 0u, RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8) == 0 &&
            rdna4_agdc_rd32(pc, 0x08u) == 0u && rdna4_agdc_rd32(pc, 0x1cu) == 0u && rdna4_agdc_rd32(pc, 0x18u) == 0u,
            "offline secondary 0x711 IB returns count=0 instead of primary bounds");

    rdna4_le32(pc, 0x04u, RDNA4_AGDC_GAMMA_TYPE);
    s.check(rdna4_agdc_fill_pipeline_caps_ex(pc, sizeof(pc), 0u, 0u, RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8) == 0 &&
            rdna4_agdc_rd32(pc, 0x08u) == 1u &&
            rdna4_agdc_rd32(pc, 0x0cu) == RDNA4_AGDC_GAMMA_FLAG_FLAT_ONLY &&
            rdna4_agdc_rd64(pc, 0x34u) == RDNA4_AGDC_GAMMA_ENTRY_COUNT,
            "offline secondary 0x711 GAMMA keeps 256-entry LUT advertisement with flat-only flags intact");
}

} // namespace

int main() {
    Suite s;
    test_wire_builders(s);
    test_dynamic_runtime_resolution(s);
    test_native_flow_ordering(s);
    test_multidisplay_hotplug_and_format_transitions(s);
    test_secondary_geometry_isolation(s);
    std::printf("native_agdc_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
