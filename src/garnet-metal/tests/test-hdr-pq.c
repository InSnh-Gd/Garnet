// test-hdr-pq.c: host C11 tests for HDR10 ST.2084 PQ math, primaries matrices,
// 'w30r'/FP16 decode, scanout classification truth table, push-constant bounds, and SPIR-V sanity.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_hdr_pq.h"

static unsigned g_checks, g_fails;

#define CHECK(name, cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fails++; \
        fprintf(stderr, "FAIL [%s:%d] %s\n", __FILE__, __LINE__, (name)); \
    } \
} while (0)

static void test_st2084_goldens(void) {
    CHECK("pq 0 nits exact 0.0", garnet_pq_encode_nits(0.0f) == 0.0f);
    CHECK("pq 100 nits ~= 0.5081", fabsf(garnet_pq_encode_nits(100.0f) - 0.50807842f) < 1e-4f);
    CHECK("pq 203 nits ~= 0.5807", fabsf(garnet_pq_encode_nits(203.0f) - 0.58068888f) < 1e-4f);
    CHECK("pq 1000 nits ~= 0.7518", fabsf(garnet_pq_encode_nits(1000.0f) - 0.75182710f) < 1e-4f);
    CHECK("pq 10000 nits exact 1.0", garnet_pq_encode_nits(10000.0f) == 1.0f);

    CHECK("pq quant10 goldens",
          garnet_pq_quant10(garnet_pq_encode_nits(0.0f)) == 0u &&
          garnet_pq_quant10(garnet_pq_encode_nits(100.0f)) == 520u &&
          garnet_pq_quant10(garnet_pq_encode_nits(203.0f)) == 594u &&
          garnet_pq_quant10(garnet_pq_encode_nits(1000.0f)) == 769u &&
          garnet_pq_quant10(garnet_pq_encode_nits(10000.0f)) == 1023u);

    // Clamping to [0, 10000] nits with no tone-mapping; NaN and negatives fail closed to 0.
    CHECK("pq negative/NaN clamp to 0",
          garnet_pq_encode_nits(-1.0f) == 0.0f &&
          garnet_pq_encode_nits(-0.0f) == 0.0f &&
          garnet_pq_encode_nits(-INFINITY) == 0.0f &&
          garnet_pq_encode_nits(NAN) == 0.0f);
    CHECK("pq >10000/+inf clamp to 1",
          garnet_pq_encode_nits(10001.0f) == 1.0f &&
          garnet_pq_encode_nits(1e9f) == 1.0f &&
          garnet_pq_encode_nits(INFINITY) == 1.0f);

    // Strict monotonicity across 1024 log-spaced luminance samples in [0.001, 10000] nits.
    float prev = 0.0f;
    unsigned mono_ok = 1u;
    for (unsigned i = 0; i < 1024u; i++) {
        double t = (double)i / 1023.0;
        float nits = (float)pow(10.0, -3.0 + 7.0 * t);
        float cur = garnet_pq_encode_nits(nits);
        if (!(cur >= prev && cur <= 1.0f)) { mono_ok = 0u; break; }
        prev = cur;
    }
    CHECK("pq monotonic across [0.001, 10000] nits", mono_ok == 1u);

    // refWhiteNits bounds [80, 1000], default 203 fail-closed.
    CHECK("refWhite valid bounds",
          garnet_hdr_sanitize_ref_white(80.0f) == 80.0f &&
          garnet_hdr_sanitize_ref_white(203.0f) == 203.0f &&
          garnet_hdr_sanitize_ref_white(1000.0f) == 1000.0f);
    CHECK("refWhite invalid falls back to 203",
          garnet_hdr_sanitize_ref_white(0.0f) == 203.0f &&
          garnet_hdr_sanitize_ref_white(79.9f) == 203.0f &&
          garnet_hdr_sanitize_ref_white(1000.1f) == 203.0f &&
          garnet_hdr_sanitize_ref_white(-50.0f) == 203.0f &&
          garnet_hdr_sanitize_ref_white(NAN) == 203.0f &&
          garnet_hdr_sanitize_ref_white(INFINITY) == 203.0f);
}

static void test_primaries_matrices(void) {
    const garnet_colorspace_t spaces[3] = {
        GARNET_CS_EXT_LINEAR_SRGB,
        GARNET_CS_EXT_LINEAR_DISPLAY_P3,
        GARNET_CS_EXT_LINEAR_ITUR_2020,
    };
    for (unsigned s = 0; s < 3u; s++) {
        float m[3][4];
        CHECK("primaries matrix succeeds for ext linear space", garnet_hdr_primaries_matrix(spaces[s], m) == 1);
        for (unsigned r = 0; r < 3u; r++) {
            float sum = m[r][0] + m[r][1] + m[r][2];
            CHECK("primaries D65 white (1,1,1)->(1,1,1) invariant", fabsf(sum - 1.0f) < 1e-6f);
            CHECK("primaries 4th pad element is 0", m[r][3] == 0.0f);
        }
        // D65 white at 1.0 * 203 nits encodes identically to 594 across all three source gamuts.
        uint32_t px = garnet_hdr_encode_argb2101010_pixel(1.0f, 1.0f, 1.0f, spaces[s], 203.0f);
        CHECK("D65 white encodes to opaque 594/594/594",
              (px >> 30) == 3u &&
              ((px >> 20) & 0x3FFu) == 594u &&
              ((px >> 10) & 0x3FFu) == 594u &&
              (px & 0x3FFu) == 594u);
    }

    // BT.2020 luminance Y = 0.2627*R + 0.6780*G + 0.0593*B matches source red primary luminance.
    float ms[3][4], mp[3][4], mb[3][4];
    (void)garnet_hdr_primaries_matrix(GARNET_CS_EXT_LINEAR_SRGB, ms);
    (void)garnet_hdr_primaries_matrix(GARNET_CS_EXT_LINEAR_DISPLAY_P3, mp);
    (void)garnet_hdr_primaries_matrix(GARNET_CS_EXT_LINEAR_ITUR_2020, mb);
    float y_srgb_red = 0.2627f * ms[0][0] + 0.6780f * ms[1][0] + 0.0593f * ms[2][0];
    float y_p3_red   = 0.2627f * mp[0][0] + 0.6780f * mp[1][0] + 0.0593f * mp[2][0];
    CHECK("sRGB red preserves CIE Y ~= 0.2126", fabsf(y_srgb_red - 0.212639f) < 2e-4f);
    CHECK("Display P3 red preserves CIE Y ~= 0.2290", fabsf(y_p3_red - 0.228975f) < 2e-4f);
    CHECK("BT.2020 matrix is exact identity",
          mb[0][0] == 1.0f && mb[0][1] == 0.0f && mb[0][2] == 0.0f &&
          mb[1][0] == 0.0f && mb[1][1] == 1.0f && mb[1][2] == 0.0f &&
          mb[2][0] == 0.0f && mb[2][1] == 0.0f && mb[2][2] == 1.0f);

    // Wide-gamut color represented with negative extended-linear sRGB R keeps positive BT.2020 R/G.
    uint32_t wide = garnet_hdr_encode_argb2101010_pixel(-0.2f, 1.1f, 0.0f, GARNET_CS_EXT_LINEAR_SRGB, 203.0f);
    CHECK("extended-linear negative channel transforms before clamping",
          ((wide >> 20) & 0x3FFu) > 0u && ((wide >> 10) & 0x3FFu) > 590u);

    // Pure Display P3 red has slight negative BT.2020 blue that clamps cleanly to 0.
    uint32_t p3r = garnet_hdr_encode_argb2101010_pixel(1.0f, 0.0f, 0.0f, GARNET_CS_EXT_LINEAR_DISPLAY_P3, 203.0f);
    CHECK("Display P3 red negative BT.2020 B clamps to 0", (p3r & 0x3FFu) == 0u && ((p3r >> 20) & 0x3FFu) > 500u);

    // Non-linear or unknown colorspace fails closed.
    float bad[3][4];
    CHECK("rejects unknown/SDR/PQ primaries matrix",
          garnet_hdr_primaries_matrix(GARNET_CS_UNKNOWN, bad) == 0 &&
          garnet_hdr_primaries_matrix(GARNET_CS_SDR, bad) == 0 &&
          garnet_hdr_primaries_matrix(GARNET_CS_ITUR_2100_PQ, bad) == 0 &&
          bad[0][0] == 0.0f && bad[1][1] == 0.0f && bad[2][2] == 0.0f);
}

static void test_w30r_and_f16(void) {
    float rgb[3];
    // 384 -> 0.0, 895 -> 1.0, top 2 bits ignored.
    uint32_t p0 = (0u << 30) | (384u << 20) | (895u << 10) | 0u;
    uint32_t p1 = (3u << 30) | (384u << 20) | (895u << 10) | 1023u;
    garnet_hdr_decode_w30r(p0, rgb);
    CHECK("w30r 384->0.0, 895->1.0, 0->-384/511",
          rgb[0] == 0.0f && rgb[1] == 1.0f && fabsf(rgb[2] - (-384.0f / 511.0f)) < 1e-6f);
    garnet_hdr_decode_w30r(p1, rgb);
    CHECK("w30r top-2-bits ignored and 1023->639/511",
          rgb[0] == 0.0f && rgb[1] == 1.0f && fabsf(rgb[2] - (639.0f / 511.0f)) < 1e-6f);

    // Out-of-range negative w30r clamps to 0 nits; extended >1.0 encodes > reference white.
    uint32_t neg_px = garnet_hdr_encode_argb2101010_pixel(rgb[2] - 2.0f, -0.75f, 0.0f,
                                                          GARNET_CS_EXT_LINEAR_ITUR_2020, 203.0f);
    CHECK("w30r negative clamps to opaque black", neg_px == 0xC0000000u);
    uint32_t hi_px = garnet_hdr_encode_argb2101010_pixel(639.0f / 511.0f, 639.0f / 511.0f, 639.0f / 511.0f,
                                                         GARNET_CS_EXT_LINEAR_ITUR_2020, 203.0f);
    CHECK("w30r 1023 (~253.85 nits) encodes > 594",
          ((hi_px >> 20) & 0x3FFu) == 618u &&
          ((hi_px >> 10) & 0x3FFu) == 618u &&
          (hi_px & 0x3FFu) == 618u);

    // IEEE 754 binary16 round-trip.
    const float vals[] = { 0.0f, -0.0f, 0.25f, 1.0f, 2.0f, 4.0f, -0.5f, 49.25f, 65504.0f };
    for (unsigned i = 0; i < (unsigned)(sizeof vals / sizeof vals[0]); i++) {
        uint16_t h = garnet_hdr_f32_to_f16(vals[i]);
        float rt = garnet_hdr_f16_to_f32(h);
        CHECK("f16 round-trip exact", rt == vals[i]);
    }
    CHECK("f16 subnormal min positive", fabsf(garnet_hdr_f16_to_f32(0x0001u) - 5.9604645e-8f) < 1e-12f);
    CHECK("f16 +inf/-inf/NaN",
          isinf(garnet_hdr_f16_to_f32(0x7C00u)) && garnet_hdr_f16_to_f32(0x7C00u) > 0.0f &&
          isinf(garnet_hdr_f16_to_f32(0xFC00u)) && garnet_hdr_f16_to_f32(0xFC00u) < 0.0f &&
          isnan(garnet_hdr_f16_to_f32(0x7E00u)));
}

static void test_classify_truth_table(void) {
    const uint32_t fmts[] = { 0u, 8u, 10u, 24u, 25u, 99u };
    const uint32_t fourccs[] = {
        RDNA4S_FOURCC_BGRA, RDNA4S_FOURCC_L10R, RDNA4S_FOURCC_RGHA, RDNA4S_FOURCC_W30R,
        0u, 0x52474241u /* 'RGBA' */, 0x78343230u /* 'x420' */
    };
    const garnet_colorspace_t css[] = {
        GARNET_CS_UNKNOWN, GARNET_CS_SDR, GARNET_CS_ITUR_2100_PQ,
        GARNET_CS_EXT_LINEAR_SRGB, GARNET_CS_EXT_LINEAR_DISPLAY_P3, GARNET_CS_EXT_LINEAR_ITUR_2020
    };

    unsigned mismatches = 0u, total = 0u;
    for (unsigned fi = 0; fi < 6u; fi++) {
        for (uint32_t hdr = 0u; hdr <= 1u; hdr++) {
            for (unsigned ci = 0; ci < 7u; ci++) {
                for (unsigned si = 0; si < 6u; si++) {
                    uint32_t lf = fmts[fi], fc = fourccs[ci];
                    garnet_colorspace_t cs = css[si];
                    garnet_scan_action_t expect = GARNET_SCAN_REJECT;
                    if (lf == 8u) {
                        if (fc == RDNA4S_FOURCC_BGRA) expect = GARNET_SCAN_RAW_COPY;
                    } else if (lf == 10u) {
                        if (!hdr) {
                            if (fc == RDNA4S_FOURCC_L10R) expect = GARNET_SCAN_RAW_COPY;
                            else if (fc == RDNA4S_FOURCC_BGRA) expect = GARNET_SCAN_BGRA_TO_L10R;
                        } else {
                            if (fc == RDNA4S_FOURCC_L10R && cs == GARNET_CS_ITUR_2100_PQ)
                                expect = GARNET_SCAN_RAW_COPY;
                            else if (fc == RDNA4S_FOURCC_RGHA && garnet_hdr_cs_is_ext_linear(cs))
                                expect = GARNET_SCAN_COMPUTE_PQ_FP16;
                            else if (fc == RDNA4S_FOURCC_W30R && garnet_hdr_cs_is_ext_linear(cs))
                                expect = GARNET_SCAN_COMPUTE_PQ_W30R;
                        }
                    }
                    garnet_scan_action_t got = garnet_scan_classify(lf, hdr, fc, cs);
                    if (got != expect) mismatches++;
                    garnet_scan_action_t got0 = garnet_scan_classify_ex(lf, hdr, 0u, fc, cs);
                    if (got0 != expect) mismatches++;
                    garnet_scan_action_t expect1 =
                        (expect == GARNET_SCAN_BGRA_TO_L10R) ? GARNET_SCAN_REJECT : expect;
                    garnet_scan_action_t got1 = garnet_scan_classify_ex(lf, hdr, 1u, fc, cs);
                    if (got1 != expect1) mismatches++;
                    total++;
                }
            }
        }
    }
    CHECK("exhaustive 504-case classify and native-l10r latch truth table",
          total == 504u && mismatches == 0u);

    // Colorspace name parser checks (fail-closed on non-linear extended sRGB, HLG, unknown, NULL).
    CHECK("parse kCGColorSpace names",
          garnet_hdr_parse_colorspace_name("kCGColorSpaceITUR_2100_PQ") == GARNET_CS_ITUR_2100_PQ &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceITUR_2020_PQ") == GARNET_CS_ITUR_2100_PQ &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceExtendedLinearSRGB") == GARNET_CS_EXT_LINEAR_SRGB &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceExtendedLinearDisplayP3") == GARNET_CS_EXT_LINEAR_DISPLAY_P3 &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceExtendedLinearITUR_2020") == GARNET_CS_EXT_LINEAR_ITUR_2020 &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceSRGB") == GARNET_CS_SDR &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceDisplayP3") == GARNET_CS_SDR &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceExtendedSRGB") == GARNET_CS_UNKNOWN &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceITUR_2100_HLG") == GARNET_CS_UNKNOWN &&
          garnet_hdr_parse_colorspace_name(NULL) == GARNET_CS_UNKNOWN &&
          garnet_hdr_parse_colorspace_name("") == GARNET_CS_UNKNOWN);
}

static void test_geom_and_push_constants(void) {
    // Representative generic display profiles (1080p, 1440p, 4K, 5K with padded strides).
    const struct { uint32_t w, h, dst_pitch; } profiles[] = {
        { 1920u, 1080u,  7680u },
        { 2560u, 1440u, 10240u },
        { 3840u, 2160u, 15616u },
        { 5120u, 2880u, 20480u },
    };
    for (unsigned i = 0; i < 4u; i++) {
        uint32_t w = profiles[i].w, h = profiles[i].h, dp = profiles[i].dst_pitch;
        uint32_t fp16_bpr = w * 8u + 256u;
        CHECK("geom raw copy exact pitch passes",
              garnet_hdr_src_geom_ok(GARNET_SCAN_RAW_COPY, w, h, dp, (uint64_t)dp * h, w, h, dp) == 1);
        CHECK("geom raw copy mismatched pitch fails",
              garnet_hdr_src_geom_ok(GARNET_SCAN_RAW_COPY, w, h, dp + 64u, (uint64_t)(dp + 64u) * h, w, h, dp) == 0);
        CHECK("geom fp16 padded pitch passes",
              garnet_hdr_src_geom_ok(GARNET_SCAN_COMPUTE_PQ_FP16, w, h, fp16_bpr, (uint64_t)fp16_bpr * h, w, h, dp) == 1);
        CHECK("geom fp16 undersized alloc fails",
              garnet_hdr_src_geom_ok(GARNET_SCAN_COMPUTE_PQ_FP16, w, h, fp16_bpr, (uint64_t)fp16_bpr * h - 1u, w, h, dp) == 0);
        CHECK("geom fp16 unaligned pitch fails",
              garnet_hdr_src_geom_ok(GARNET_SCAN_COMPUTE_PQ_FP16, w, h, w * 8u + 2u, (uint64_t)(w * 8u + 2u) * h, w, h, dp) == 0);
        CHECK("geom w30r passes",
              garnet_hdr_src_geom_ok(GARNET_SCAN_COMPUTE_PQ_W30R, w, h, w * 4u, (uint64_t)w * 4u * h, w, h, dp) == 1);
        CHECK("geom bgra-to-l10r passes with exact or padded 4B pitch",
              garnet_hdr_src_geom_ok(GARNET_SCAN_BGRA_TO_L10R, w, h, dp, (uint64_t)dp * h, w, h, dp) == 1 &&
              garnet_hdr_src_geom_ok(GARNET_SCAN_BGRA_TO_L10R, w, h, w * 4u + 64u,
                                     (uint64_t)(w * 4u + 64u) * h, w, h, dp) == 1 &&
              garnet_hdr_src_geom_ok(GARNET_SCAN_BGRA_TO_L10R, w, h, dp, (uint64_t)dp * h - 1u, w, h, dp) == 0 &&
              garnet_hdr_src_geom_ok(GARNET_SCAN_BGRA_TO_L10R, w, h, w * 4u + 2u,
                                     (uint64_t)(w * 4u + 2u) * h, w, h, dp) == 0);

        garnet_hdr_pq_pc_t pc;
        CHECK("fill_pc fp16 valid",
              garnet_hdr_pq_fill_pc(&pc, GARNET_SCAN_COMPUTE_PQ_FP16, GARNET_CS_EXT_LINEAR_DISPLAY_P3,
                                    w, h, fp16_bpr, dp, 4096u, 203.0f) == 1 &&
              pc.width == w && pc.height == h && pc.srcPitchBytes == fp16_bpr &&
              pc.dstPitchBytes == dp && pc.mode == GARNET_HDR_PQ_MODE_FP16 &&
              pc.refWhiteNits == 203.0f && pc.srcOffsetBytes == 4096u && pc.reserved == 0u);
        CHECK("fill_pc bgra-to-l10r accepts GARNET_CS_UNKNOWN with mode 2",
              garnet_hdr_pq_fill_pc(&pc, GARNET_SCAN_BGRA_TO_L10R, GARNET_CS_UNKNOWN,
                                    w, h, dp, dp, 0u, 0.0f) == 1 &&
              pc.width == w && pc.height == h && pc.srcPitchBytes == dp &&
              pc.dstPitchBytes == dp && pc.mode == GARNET_HDR_PQ_MODE_BGRA8_TO_L10R &&
              pc.srcOffsetBytes == 0u && pc.reserved == 0u);
    }

    garnet_hdr_pq_pc_t bad;
    CHECK("fill_pc rejects raw-copy / bad cs / bad align / narrow pitch",
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_RAW_COPY, GARNET_CS_EXT_LINEAR_SRGB, 64u, 64u, 512u, 256u, 0u, 203.0f) == 0 &&
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_COMPUTE_PQ_FP16, GARNET_CS_ITUR_2100_PQ, 64u, 64u, 512u, 256u, 0u, 203.0f) == 0 &&
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_COMPUTE_PQ_FP16, GARNET_CS_EXT_LINEAR_SRGB, 64u, 64u, 256u, 256u, 0u, 203.0f) == 0 &&
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_COMPUTE_PQ_W30R, GARNET_CS_EXT_LINEAR_SRGB, 64u, 64u, 256u, 256u, 2u, 203.0f) == 0 &&
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_COMPUTE_PQ_W30R, GARNET_CS_EXT_LINEAR_SRGB, 0u, 64u, 256u, 256u, 0u, 203.0f) == 0 &&
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_BGRA_TO_L10R, GARNET_CS_UNKNOWN, 64u, 64u, 252u, 256u, 0u, 0.0f) == 0 &&
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_BGRA_TO_L10R, GARNET_CS_UNKNOWN, 64u, 64u, 256u, 256u, 2u, 0.0f) == 0);

    uint32_t gx = 0u, gy = 0u;
    garnet_hdr_pq_dispatch_groups(1u, 9u, &gx, &gy);
    CHECK("dispatch groups 1x9 -> 1x2", gx == 1u && gy == 2u);
    garnet_hdr_pq_dispatch_groups(3840u, 2160u, &gx, &gy);
    CHECK("dispatch groups 3840x2160 -> 480x270", gx == 480u && gy == 270u);
    garnet_hdr_pq_dispatch_groups(0u, 0u, &gx, &gy);
    CHECK("dispatch groups 0x0 -> 0x0", gx == 0u && gy == 0u);
}

static void test_bgra8_to_l10r_goldens(void) {
    CHECK("bgra-to-l10r action metadata",
          garnet_scan_action_uses_compute(GARNET_SCAN_BGRA_TO_L10R) == 1 &&
          !strcmp(garnet_hdr_action_name(GARNET_SCAN_BGRA_TO_L10R), "bgra-to-l10r"));
    CHECK("bgra-to-l10r opaque black -> 0xC0000000",
          garnet_bgra8_to_l10r_pixel(0xFF000000u) == 0xC0000000u);
    CHECK("bgra-to-l10r opaque white -> 0xFFFFFFFF",
          garnet_bgra8_to_l10r_pixel(0xFFFFFFFFu) == 0xFFFFFFFFu);
    CHECK("bgra-to-l10r transparent black -> 0x00000000",
          garnet_bgra8_to_l10r_pixel(0x00000000u) == 0x00000000u);
    CHECK("bgra-to-l10r primary R/G/B exact",
          garnet_bgra8_to_l10r_pixel(0xFFFF0000u) == 0xFFF00000u &&
          garnet_bgra8_to_l10r_pixel(0xFF00FF00u) == 0xC00FFC00u &&
          garnet_bgra8_to_l10r_pixel(0xFF0000FFu) == 0xC00003FFu);
    CHECK("bgra-to-l10r 2-bit alpha extraction",
          (garnet_bgra8_to_l10r_pixel(0x3F000000u) >> 30) == 0u &&
          (garnet_bgra8_to_l10r_pixel(0x40000000u) >> 30) == 1u &&
          (garnet_bgra8_to_l10r_pixel(0x80000000u) >> 30) == 2u &&
          (garnet_bgra8_to_l10r_pixel(0xC0000000u) >> 30) == 3u);

    unsigned all_ok = 1u;
    uint32_t prev = 0u;
    for (uint32_t c8 = 0u; c8 < 256u; ++c8) {
        uint32_t expect10 = (c8 << 2u) | (c8 >> 6u);
        uint32_t px = garnet_bgra8_to_l10r_pixel(0xFF000000u | (c8 << 16u) | (c8 << 8u) | c8);
        uint32_t r10 = (px >> 20u) & 0x3FFu;
        uint32_t g10 = (px >> 10u) & 0x3FFu;
        uint32_t b10 =  px         & 0x3FFu;
        if ((px >> 30u) != 3u || r10 != expect10 || g10 != expect10 || b10 != expect10 || r10 < prev) {
            all_ok = 0u;
            break;
        }
        prev = r10;
    }
    CHECK("bgra-to-l10r 256-level bit expansion exact & monotonic", all_ok == 1u);
}

static void test_embedded_spv_sanity(void) {
    const size_t nbytes = sizeof garnet_hdr_pq_comp_spv;
    const size_t nwords = nbytes / sizeof(uint32_t);
    CHECK("spv 4-byte aligned and non-trivial", (nbytes & 3u) == 0u && nwords >= 20u);
    CHECK("spv header magic/version/bound/schema",
          garnet_hdr_pq_comp_spv[0] == 0x07230203u &&
          garnet_hdr_pq_comp_spv[1] >= 0x00010000u && garnet_hdr_pq_comp_spv[1] <= 0x00010600u &&
          garnet_hdr_pq_comp_spv[3] > 0u && garnet_hdr_pq_comp_spv[4] == 0u);

    // Walk every SPIR-V instruction verifying stream integrity, GLCompute entry point,
    // 8x8x1 LocalSize, and absence of NonWritable/NonReadable aliasing decorations for in-place src==dst.
    size_t i = 5u;
    int saw_entry_glcompute = 0, saw_local_8x8x1 = 0, saw_alias_qual = 0, stream_ok = 1;
    while (i < nwords) {
        uint32_t insn = garnet_hdr_pq_comp_spv[i];
        uint32_t wc = insn >> 16;
        uint32_t op = insn & 0xFFFFu;
        if (wc == 0u || i + wc > nwords) { stream_ok = 0; break; }
        if (op == 15u /* OpEntryPoint */ && wc >= 4u && garnet_hdr_pq_comp_spv[i + 1u] == 5u /* GLCompute */)
            saw_entry_glcompute = 1;
        if (op == 16u /* OpExecutionMode */ && wc == 6u && garnet_hdr_pq_comp_spv[i + 2u] == 17u /* LocalSize */ &&
            garnet_hdr_pq_comp_spv[i + 3u] == 8u && garnet_hdr_pq_comp_spv[i + 4u] == 8u && garnet_hdr_pq_comp_spv[i + 5u] == 1u)
            saw_local_8x8x1 = 1;
        if ((op == 71u /* OpDecorate */ && wc >= 3u &&
             (garnet_hdr_pq_comp_spv[i + 2u] == 24u /* NonWritable */ ||
              garnet_hdr_pq_comp_spv[i + 2u] == 25u /* NonReadable */)) ||
            (op == 72u /* OpMemberDecorate */ && wc >= 4u &&
             (garnet_hdr_pq_comp_spv[i + 3u] == 24u /* NonWritable */ ||
              garnet_hdr_pq_comp_spv[i + 3u] == 25u /* NonReadable */)))
            saw_alias_qual = 1;
        i += wc;
    }
    CHECK("spv instruction stream intact", stream_ok == 1 && i == nwords);
    CHECK("spv declares GLCompute entry and LocalSize 8x8x1", saw_entry_glcompute == 1 && saw_local_8x8x1 == 1);
    CHECK("spv drops NonWritable/NonReadable for in-place src==dst", saw_alias_qual == 0);
}

int main(void) {
    test_st2084_goldens();
    test_primaries_matrices();
    test_w30r_and_f16();
    test_bgra8_to_l10r_goldens();
    test_classify_truth_table();
    test_geom_and_push_constants();
    test_embedded_spv_sanity();
    printf("test-hdr-pq: %u checks, %u failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
