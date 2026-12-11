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

    // Extended sRGB and SDR Rec.709/sRGB share Rec.709->BT.2020 primaries.
    float me[3][4], md[3][4];
    CHECK("ext sRGB and SDR return Rec.709->BT.2020 matrix",
          garnet_hdr_primaries_matrix(GARNET_CS_EXT_SRGB, me) == 1 &&
          garnet_hdr_primaries_matrix(GARNET_CS_SDR, md) == 1 &&
          memcmp(me, ms, sizeof ms) == 0 && memcmp(md, ms, sizeof ms) == 0);

    // Unknown or already-PQ colorspace fails closed.
    float bad[3][4];
    CHECK("rejects unknown/PQ primaries matrix",
          garnet_hdr_primaries_matrix(GARNET_CS_UNKNOWN, bad) == 0 &&
          garnet_hdr_primaries_matrix(GARNET_CS_ITUR_2100_PQ, bad) == 0 &&
          bad[0][0] == 0.0f && bad[1][1] == 0.0f && bad[2][2] == 0.0f);
}

static void test_srgb_eotf_oetf_and_sdr_goldens(void) {
    // Extended sRGB EOTF goldens, odd symmetry, knee continuity, and NaN fail-closed.
    CHECK("sRGB EOTF endpoints and knee",
          garnet_srgb_eotf(0.0f) == 0.0f &&
          garnet_srgb_eotf(1.0f) == 1.0f &&
          garnet_srgb_eotf(-1.0f) == -1.0f &&
          fabsf(garnet_srgb_eotf(0.04045f) - 0.0031308f) < 1e-6f &&
          fabsf(garnet_srgb_eotf(0.5f) - 0.21404114f) < 1e-5f &&
          fabsf(garnet_srgb_eotf(-0.5f) + 0.21404114f) < 1e-5f &&
          garnet_srgb_eotf(2.0f) > 4.9f &&
          garnet_srgb_eotf(NAN) == 0.0f);

    // sRGB OETF goldens, clamping, and round-trip with EOTF.
    CHECK("sRGB OETF endpoints and clamping",
          garnet_srgb_oetf(0.0f) == 0.0f &&
          garnet_srgb_oetf(-0.5f) == 0.0f &&
          garnet_srgb_oetf(NAN) == 0.0f &&
          garnet_srgb_oetf(1.0f) == 1.0f &&
          garnet_srgb_oetf(2.5f) == 1.0f &&
          garnet_srgb_oetf(INFINITY) == 1.0f &&
          fabsf(garnet_srgb_oetf(0.21404114f) - 0.5f) < 1e-5f);

    unsigned rt_ok = 1u;
    for (unsigned i = 0u; i <= 255u; ++i) {
        float x = (float)i / 255.0f;
        float y = garnet_srgb_oetf(garnet_srgb_eotf(x));
        if (fabsf(y - x) > 1e-5f) { rt_ok = 0u; break; }
    }
    CHECK("sRGB OETF(EOTF(x)) round-trip across [0, 1]", rt_ok == 1u);

    // Extended sRGB and SDR Rec.709/sRGB -> BT.2020 ST.2084 PQ goldens.
    const uint32_t srgb_white = garnet_hdr_encode_argb2101010_pixel(1.0f, 1.0f, 1.0f, GARNET_CS_EXT_SRGB, 203.0f);
    const uint32_t sdr_white  = garnet_hdr_encode_argb2101010_pixel(1.0f, 1.0f, 1.0f, GARNET_CS_SDR, 203.0f);
    CHECK("sRGB/SDR D65 white encodes to opaque 594/594/594",
          srgb_white == sdr_white && (srgb_white >> 30) == 3u &&
          ((srgb_white >> 20) & 0x3FFu) == 594u &&
          ((srgb_white >> 10) & 0x3FFu) == 594u &&
          (srgb_white & 0x3FFu) == 594u);

    const uint32_t srgb_mid = garnet_hdr_encode_argb2101010_pixel(0.5f, 0.5f, 0.5f, GARNET_CS_EXT_SRGB, 203.0f);
    const uint32_t lin_mid  = garnet_hdr_encode_argb2101010_pixel(0.5f, 0.5f, 0.5f, GARNET_CS_EXT_LINEAR_SRGB, 203.0f);
    const uint32_t exp_mid  = garnet_pq_quant10(garnet_pq_encode_nits(0.21404114f * 203.0f));
    CHECK("sRGB 0.5 applies EOTF (~43.45 nits) strictly darker than linear 0.5",
          ((srgb_mid >> 20) & 0x3FFu) == exp_mid &&
          ((srgb_mid >> 20) & 0x3FFu) < ((lin_mid >> 20) & 0x3FFu));

    const uint32_t srgb_wide = garnet_hdr_encode_argb2101010_pixel(-0.2f, 1.1f, 0.0f, GARNET_CS_EXT_SRGB, 203.0f);
    const uint32_t srgb_edr  = garnet_hdr_encode_argb2101010_pixel(2.0f, 2.0f, 2.0f, GARNET_CS_EXT_SRGB, 203.0f);
    CHECK("extended sRGB preserves negative wide-gamut and >1.0 EDR headroom",
          ((srgb_wide >> 20) & 0x3FFu) > 0u && ((srgb_wide >> 10) & 0x3FFu) > 594u &&
          ((srgb_edr >> 20) & 0x3FFu) > 700u);

    // l10r normalized decode + sRGB EOTF -> PQ path.
    float lrgb[3];
    garnet_hdr_decode_l10r((3u << 30) | (0u << 20) | (512u << 10) | 1023u, lrgb);
    CHECK("l10r decode 0/512/1023",
          lrgb[0] == 0.0f && fabsf(lrgb[1] - (512.0f / 1023.0f)) < 1e-6f && lrgb[2] == 1.0f);

    // SDR 10-bit wide-color w30r and FP16 clamp+encode goldens (gamma and linear->sRGB OETF).
    const uint32_t w30_blk = (3u << 30) | (384u << 20) | (384u << 10) | 384u;
    const uint32_t w30_wht = (3u << 30) | (895u << 20) | (895u << 10) | 895u;
    const uint32_t w30_ext = (0u << 30) | (0u << 20) | (640u << 10) | 1023u;
    const uint32_t w30_lin = (3u << 30) | (493u << 20) | (493u << 10) | 493u; /* ~0.2133 linear */
    CHECK("SDR w30r gamma black/white/clamp",
          garnet_sdr_w30r_to_l10r_pixel(w30_blk, GARNET_CS_EXT_SRGB) == 0xC0000000u &&
          garnet_sdr_w30r_to_l10r_pixel(w30_wht, GARNET_CS_SDR) == 0xFFFFFFFFu &&
          garnet_sdr_w30r_to_l10r_pixel(w30_ext, GARNET_CS_UNKNOWN) == ((3u << 30) | (0u << 20) | (513u << 10) | 1023u));
    const uint32_t w30_lin_out = garnet_sdr_w30r_to_l10r_pixel(w30_lin, GARNET_CS_EXT_LINEAR_SRGB);
    const uint32_t w30_gam_out = garnet_sdr_w30r_to_l10r_pixel(w30_lin, GARNET_CS_EXT_SRGB);
    CHECK("SDR w30r linear applies sRGB OETF",
          ((w30_lin_out >> 20) & 0x3FFu) >= 508u && ((w30_lin_out >> 20) & 0x3FFu) <= 514u &&
          ((w30_lin_out >> 20) & 0x3FFu) > ((w30_gam_out >> 20) & 0x3FFu));

    const uint16_t h0 = garnet_hdr_f32_to_f16(0.0f);
    const uint16_t h1 = garnet_hdr_f32_to_f16(1.0f);
    const uint16_t h_half = garnet_hdr_f32_to_f16(0.5f);
    const uint16_t h_neg = garnet_hdr_f32_to_f16(-0.5f);
    const uint16_t h_hi = garnet_hdr_f32_to_f16(2.5f);
    const uint16_t h_lin = garnet_hdr_f32_to_f16(0.21404114f);
    CHECK("SDR FP16 gamma black/white/mid/clamp/NaN",
          garnet_sdr_fp16_to_l10r_pixel(h0, h0, h0, GARNET_CS_EXT_SRGB) == 0xC0000000u &&
          garnet_sdr_fp16_to_l10r_pixel(h1, h1, h1, GARNET_CS_SDR) == 0xFFFFFFFFu &&
          garnet_sdr_fp16_to_l10r_pixel(h_neg, h_half, h_hi, GARNET_CS_UNKNOWN) == ((3u << 30) | (0u << 20) | (512u << 10) | 1023u) &&
          garnet_sdr_fp16_to_l10r_pixel(0x7E00u, 0xFC00u, 0x7C00u, GARNET_CS_EXT_SRGB) == ((3u << 30) | (0u << 20) | (0u << 10) | 1023u));
    const uint32_t fp_lin_out = garnet_sdr_fp16_to_l10r_pixel(h_lin, h_lin, h_lin, GARNET_CS_EXT_LINEAR_DISPLAY_P3);
    const uint32_t fp_gam_out = garnet_sdr_fp16_to_l10r_pixel(h_lin, h_lin, h_lin, GARNET_CS_EXT_SRGB);
    const uint32_t exp_fp_lin = garnet_pq_quant10(garnet_srgb_oetf(garnet_hdr_f16_to_f32(h_lin)));
    CHECK("SDR FP16 linear applies sRGB OETF",
          exp_fp_lin >= 511u && exp_fp_lin <= 512u &&
          ((fp_lin_out >> 20) & 0x3FFu) == exp_fp_lin &&
          ((fp_lin_out >> 10) & 0x3FFu) == exp_fp_lin &&
          (fp_lin_out & 0x3FFu) == exp_fp_lin &&
          ((fp_lin_out >> 20) & 0x3FFu) > ((fp_gam_out >> 20) & 0x3FFu));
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
        GARNET_CS_EXT_LINEAR_SRGB, GARNET_CS_EXT_LINEAR_DISPLAY_P3, GARNET_CS_EXT_LINEAR_ITUR_2020,
        GARNET_CS_EXT_SRGB
    };

    unsigned mismatches = 0u, total = 0u;
    for (unsigned fi = 0; fi < 6u; fi++) {
        for (uint32_t hdr = 0u; hdr <= 1u; hdr++) {
            for (unsigned ci = 0; ci < 7u; ci++) {
                for (unsigned si = 0; si < 7u; si++) {
                    uint32_t lf = fmts[fi], fc = fourccs[ci];
                    garnet_colorspace_t cs = css[si];
                    garnet_scan_action_t expect = GARNET_SCAN_REJECT;
                    if (lf == 8u) {
                        if (fc == RDNA4S_FOURCC_BGRA) expect = GARNET_SCAN_RAW_COPY;
                        else if (fc == RDNA4S_FOURCC_RGHA) expect = GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8;
                    } else if (lf == 10u) {
                        if (!hdr) {
                            if (fc == RDNA4S_FOURCC_L10R) expect = GARNET_SCAN_RAW_COPY;
                            else if (fc == RDNA4S_FOURCC_BGRA) expect = GARNET_SCAN_BGRA_TO_L10R;
                            else if (fc == RDNA4S_FOURCC_W30R) expect = GARNET_SCAN_COMPUTE_SDR_W30R;
                            else if (fc == RDNA4S_FOURCC_RGHA) expect = GARNET_SCAN_COMPUTE_SDR_FP16;
                        } else {
                            if (fc == RDNA4S_FOURCC_L10R) {
                                if (cs == GARNET_CS_ITUR_2100_PQ || cs == GARNET_CS_SDR) expect = GARNET_SCAN_RAW_COPY;
                                else if (cs == GARNET_CS_EXT_SRGB) expect = GARNET_SCAN_COMPUTE_SRGB_PQ_L10R;
                            } else if (fc == RDNA4S_FOURCC_RGHA) {
                                if (garnet_hdr_cs_is_ext_linear(cs)) expect = GARNET_SCAN_COMPUTE_PQ_FP16;
                                else if (garnet_hdr_cs_is_srgb_gamma(cs)) expect = GARNET_SCAN_COMPUTE_SRGB_PQ_FP16;
                            } else if (fc == RDNA4S_FOURCC_W30R) {
                                if (garnet_hdr_cs_is_ext_linear(cs)) expect = GARNET_SCAN_COMPUTE_PQ_W30R;
                                else if (garnet_hdr_cs_is_srgb_gamma(cs)) expect = GARNET_SCAN_COMPUTE_SRGB_PQ_W30R;
                            } else if (fc == RDNA4S_FOURCC_BGRA) {
                                expect = GARNET_SCAN_BGRA_TO_L10R;
                            }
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
                    const int expect_native =
                        (lf == 10u && !hdr &&
                         ((expect == GARNET_SCAN_RAW_COPY && fc == RDNA4S_FOURCC_L10R) ||
                          (expect == GARNET_SCAN_COMPUTE_SDR_W30R && fc == RDNA4S_FOURCC_W30R) ||
                          (expect == GARNET_SCAN_COMPUTE_SDR_FP16 && fc == RDNA4S_FOURCC_RGHA))) ||
                        (lf == 10u && hdr &&
                         (((expect == GARNET_SCAN_RAW_COPY || expect == GARNET_SCAN_COMPUTE_SRGB_PQ_L10R) &&
                           fc == RDNA4S_FOURCC_L10R) ||
                          ((expect == GARNET_SCAN_COMPUTE_PQ_FP16 || expect == GARNET_SCAN_COMPUTE_SRGB_PQ_FP16) &&
                           fc == RDNA4S_FOURCC_RGHA) ||
                          ((expect == GARNET_SCAN_COMPUTE_PQ_W30R || expect == GARNET_SCAN_COMPUTE_SRGB_PQ_W30R) &&
                           fc == RDNA4S_FOURCC_W30R)));
                    if (garnet_scan_action_is_native_10bit(lf, hdr, got, fc) != (expect_native ? 1 : 0))
                        mismatches++;
                    total++;
                }
            }
        }
    }
    CHECK("exhaustive 588-case classify, HDR/SDR wide-color, and native-10bit priority table",
          total == 588u && mismatches == 0u);

    // Colorspace name parser checks (accepts ExtendedSRGB; fails closed on HLG, unknown, NULL).
    CHECK("parse kCGColorSpace names",
          garnet_hdr_parse_colorspace_name("kCGColorSpaceITUR_2100_PQ") == GARNET_CS_ITUR_2100_PQ &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceITUR_2020_PQ") == GARNET_CS_ITUR_2100_PQ &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceExtendedLinearSRGB") == GARNET_CS_EXT_LINEAR_SRGB &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceLinearSRGB") == GARNET_CS_EXT_LINEAR_SRGB &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceExtendedLinearDisplayP3") == GARNET_CS_EXT_LINEAR_DISPLAY_P3 &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceLinearDisplayP3") == GARNET_CS_EXT_LINEAR_DISPLAY_P3 &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceExtendedLinearITUR_2020") == GARNET_CS_EXT_LINEAR_ITUR_2020 &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceLinearITUR_2020") == GARNET_CS_EXT_LINEAR_ITUR_2020 &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceExtendedSRGB") == GARNET_CS_EXT_SRGB &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceSRGB") == GARNET_CS_SDR &&
          garnet_hdr_parse_colorspace_name("kCGColorSpaceDisplayP3") == GARNET_CS_SDR &&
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
        CHECK("fill_pc bgra-to-l10r selects mode 2 in SDR and mode 10 in HDR",
              garnet_hdr_pq_fill_pc(&pc, GARNET_SCAN_BGRA_TO_L10R, GARNET_CS_UNKNOWN,
                                    w, h, dp, dp, 0u, 0.0f) == 1 &&
              pc.width == w && pc.height == h && pc.srcPitchBytes == dp &&
              pc.dstPitchBytes == dp && pc.mode == GARNET_HDR_PQ_MODE_BGRA8_TO_L10R &&
              pc.srcOffsetBytes == 0u && pc.reserved == 0u &&
              garnet_hdr_pq_fill_pc_ex(&pc, GARNET_SCAN_BGRA_TO_L10R, GARNET_CS_UNKNOWN,
                                       w, h, dp, dp, 0u, 203.0f, 1u) == 1 &&
              pc.mode == GARNET_HDR_PQ_MODE_BGRA8_TO_L10R_HDR);
        CHECK("fill_pc sRGB-EOTF PQ modes 3/4/5",
              garnet_hdr_pq_fill_pc(&pc, GARNET_SCAN_COMPUTE_SRGB_PQ_FP16, GARNET_CS_EXT_SRGB,
                                    w, h, fp16_bpr, dp, 0u, 203.0f) == 1 &&
              pc.mode == GARNET_HDR_PQ_MODE_SRGB_PQ_FP16 && pc.refWhiteNits == 203.0f &&
              garnet_hdr_pq_fill_pc(&pc, GARNET_SCAN_COMPUTE_SRGB_PQ_W30R, GARNET_CS_SDR,
                                    w, h, dp, dp, 0u, 203.0f) == 1 &&
              pc.mode == GARNET_HDR_PQ_MODE_SRGB_PQ_W30R &&
              garnet_hdr_pq_fill_pc(&pc, GARNET_SCAN_COMPUTE_SRGB_PQ_L10R, GARNET_CS_SDR,
                                    w, h, dp, dp, 0u, 203.0f) == 1 &&
              pc.mode == GARNET_HDR_PQ_MODE_SRGB_PQ_L10R);
        CHECK("fill_pc SDR10 wide-color modes 6/7/8/9",
              garnet_hdr_pq_fill_pc(&pc, GARNET_SCAN_COMPUTE_SDR_FP16, GARNET_CS_EXT_SRGB,
                                    w, h, fp16_bpr, dp, 0u, 0.0f) == 1 &&
              pc.mode == GARNET_HDR_PQ_MODE_SDR_FP16 &&
              garnet_hdr_pq_fill_pc(&pc, GARNET_SCAN_COMPUTE_SDR_W30R, GARNET_CS_SDR,
                                    w, h, dp, dp, 0u, 0.0f) == 1 &&
              pc.mode == GARNET_HDR_PQ_MODE_SDR_W30R &&
              garnet_hdr_pq_fill_pc(&pc, GARNET_SCAN_COMPUTE_SDR_FP16, GARNET_CS_EXT_LINEAR_SRGB,
                                    w, h, fp16_bpr, dp, 0u, 0.0f) == 1 &&
              pc.mode == GARNET_HDR_PQ_MODE_SDR_LIN_FP16 &&
              garnet_hdr_pq_fill_pc(&pc, GARNET_SCAN_COMPUTE_SDR_W30R, GARNET_CS_EXT_LINEAR_DISPLAY_P3,
                                    w, h, dp, dp, 0u, 0.0f) == 1 &&
              pc.mode == GARNET_HDR_PQ_MODE_SDR_LIN_W30R);
        CHECK("fill_pc 8-bpc RGhA fallback modes 11/12",
              garnet_hdr_pq_fill_pc(&pc, GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8, GARNET_CS_SDR,
                                    w, h, fp16_bpr, dp, 0u, 0.0f) == 1 &&
              pc.mode == GARNET_HDR_PQ_MODE_SDR_FP16_BGRA8 &&
              garnet_hdr_pq_fill_pc(&pc, GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8, GARNET_CS_EXT_LINEAR_SRGB,
                                    w, h, fp16_bpr, dp, 0u, 0.0f) == 1 &&
              pc.mode == GARNET_HDR_PQ_MODE_SDR_LIN_FP16_BGRA8);
        CHECK("geom checks new 8-Bpp and 4-Bpp actions",
              garnet_hdr_src_geom_ok(GARNET_SCAN_COMPUTE_SRGB_PQ_FP16, w, h, fp16_bpr, (uint64_t)fp16_bpr * h, w, h, dp) == 1 &&
              garnet_hdr_src_geom_ok(GARNET_SCAN_COMPUTE_SDR_FP16, w, h, w * 4u, (uint64_t)w * 4u * h, w, h, dp) == 0 &&
              garnet_hdr_src_geom_ok(GARNET_SCAN_COMPUTE_SDR_W30R, w, h, w * 4u, (uint64_t)w * 4u * h, w, h, dp) == 1 &&
              garnet_hdr_src_geom_ok(GARNET_SCAN_COMPUTE_SRGB_PQ_L10R, w, h, dp, (uint64_t)dp * h, w, h, dp) == 1);
    }

    garnet_hdr_pq_pc_t bad;
    CHECK("fill_pc rejects raw-copy / bad cs / bad align / narrow pitch",
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_RAW_COPY, GARNET_CS_EXT_LINEAR_SRGB, 64u, 64u, 512u, 256u, 0u, 203.0f) == 0 &&
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_COMPUTE_PQ_FP16, GARNET_CS_ITUR_2100_PQ, 64u, 64u, 512u, 256u, 0u, 203.0f) == 0 &&
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_COMPUTE_PQ_FP16, GARNET_CS_EXT_SRGB, 64u, 64u, 512u, 256u, 0u, 203.0f) == 0 &&
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_COMPUTE_SRGB_PQ_FP16, GARNET_CS_EXT_LINEAR_SRGB, 64u, 64u, 512u, 256u, 0u, 203.0f) == 0 &&
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_COMPUTE_SRGB_PQ_L10R, GARNET_CS_UNKNOWN, 64u, 64u, 256u, 256u, 0u, 203.0f) == 0 &&
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_COMPUTE_PQ_FP16, GARNET_CS_EXT_LINEAR_SRGB, 64u, 64u, 256u, 256u, 0u, 203.0f) == 0 &&
          garnet_hdr_pq_fill_pc(&bad, GARNET_SCAN_COMPUTE_SDR_FP16, GARNET_CS_EXT_SRGB, 64u, 64u, 256u, 256u, 0u, 0.0f) == 0 &&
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

    /* HDR-active BGRA8 fallback uses 4x4 ordered Bayer dithering while preserving 0 and 255. */
    uint32_t bayer_seen = 0u;
    double bayer_sum = 0.0;
    uint32_t spread_mask_119 = 0u;
    int black_ok = 1, white_ok = 1, neutral_ok = 1;
    for (uint32_t y = 0u; y < 4u; ++y) {
        for (uint32_t x = 0u; x < 4u; ++x) {
            float b = garnet_hdr_bayer4x4_01(x, y);
            uint32_t idx = (uint32_t)floor(b * 16.0f);
            if (idx < 16u) bayer_seen |= (1u << idx);
            bayer_sum += b;
            if (garnet_bgra8_to_l10r_hdr_dither_pixel(0xFF000000u, x, y) != 0xC0000000u)
                black_ok = 0;
            if (garnet_bgra8_to_l10r_hdr_dither_pixel(0xFFFFFFFFu, x, y) != 0xFFFFFFFFu)
                white_ok = 0;
            uint32_t p119 = garnet_bgra8_to_l10r_hdr_dither_pixel(0xFF777777u, x, y);
            uint32_t r = (p119 >> 20u) & 0x3FFu;
            uint32_t g = (p119 >> 10u) & 0x3FFu;
            uint32_t bl = p119 & 0x3FFu;
            if (r != g || g != bl || r < 475u || r > 480u) neutral_ok = 0;
            spread_mask_119 |= (1u << (r - 475u));
        }
    }
    CHECK("hdr bgra8 4x4 Bayer dithering covers 16 levels, keeps 0/255 & neutral gray, spreads band",
          bayer_seen == 0xFFFFu && fabs(bayer_sum - 8.0) < 1e-5 &&
          black_ok == 1 && white_ok == 1 && neutral_ok == 1 &&
          __builtin_popcount(spread_mask_119) >= 4);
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

    // Also validate single-pass sampled-image Compute-PQ SPIR-V module.
    const size_t img_bytes = sizeof garnet_hdr_pq_img_comp_spv;
    const size_t img_words = img_bytes / sizeof(uint32_t);
    CHECK("img spv 4-byte aligned and non-trivial", (img_bytes & 3u) == 0u && img_words >= 20u);
    CHECK("img spv header magic/version/bound/schema",
          garnet_hdr_pq_img_comp_spv[0] == 0x07230203u &&
          garnet_hdr_pq_img_comp_spv[1] >= 0x00010000u && garnet_hdr_pq_img_comp_spv[1] <= 0x00010600u &&
          garnet_hdr_pq_img_comp_spv[3] > 0u && garnet_hdr_pq_img_comp_spv[4] == 0u);
    size_t j = 5u;
    int img_glcompute = 0, img_local_8x8x1 = 0, img_sampled_2d = 0, img_stream_ok = 1;
    while (j < img_words) {
        uint32_t insn = garnet_hdr_pq_img_comp_spv[j];
        uint32_t wc = insn >> 16;
        uint32_t op = insn & 0xFFFFu;
        if (wc == 0u || j + wc > img_words) { img_stream_ok = 0; break; }
        if (op == 15u && wc >= 4u && garnet_hdr_pq_img_comp_spv[j + 1u] == 5u) img_glcompute = 1;
        if (op == 16u && wc == 6u && garnet_hdr_pq_img_comp_spv[j + 2u] == 17u &&
            garnet_hdr_pq_img_comp_spv[j + 3u] == 8u && garnet_hdr_pq_img_comp_spv[j + 4u] == 8u &&
            garnet_hdr_pq_img_comp_spv[j + 5u] == 1u)
            img_local_8x8x1 = 1;
        // OpTypeImage (op=25): Dim=1 (2D) at word 3, Sampled=1 at word 7.
        if (op == 25u && wc >= 9u &&
            garnet_hdr_pq_img_comp_spv[j + 3u] == 1u &&
            garnet_hdr_pq_img_comp_spv[j + 7u] == 1u)
            img_sampled_2d = 1;
        j += wc;
    }
    CHECK("img spv instruction stream intact", img_stream_ok == 1 && j == img_words);
    CHECK("img spv declares GLCompute 8x8x1 and sampled 2D image",
          img_glcompute == 1 && img_local_8x8x1 == 1 && img_sampled_2d == 1);
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24u);
    p[1] = (uint8_t)(v >> 16u);
    p[2] = (uint8_t)(v >> 8u);
    p[3] = (uint8_t)v;
}

static size_t build_icc_with_cicp(uint8_t *buf, size_t cap,
                                  uint32_t leading_dummy_tags,
                                  int include_cicp,
                                  uint8_t primaries, uint8_t transfer,
                                  uint8_t matrix, uint8_t full_range) {
    const uint32_t ntags = leading_dummy_tags + (include_cicp ? 1u : 0u);
    const uint32_t table_end = 132u + ntags * 12u;
    const uint32_t dummy_off = table_end;
    const uint32_t cicp_off = dummy_off + leading_dummy_tags * 16u;
    const uint32_t total = cicp_off + (include_cicp ? 12u : 0u);
    if (total > cap) return 0u;
    memset(buf, 0, total);
    put_be32(buf + 0u, total);
    put_be32(buf + 36u, 0x61637370u /* 'acsp' */);
    put_be32(buf + 128u, ntags);
    for (uint32_t i = 0u; i < leading_dummy_tags; ++i) {
        uint8_t *ent = buf + 132u + i * 12u;
        put_be32(ent + 0u, 0x64657363u + i);
        put_be32(ent + 4u, dummy_off + i * 16u);
        put_be32(ent + 8u, 16u);
    }
    if (include_cicp) {
        uint8_t *ent = buf + 132u + leading_dummy_tags * 12u;
        put_be32(ent + 0u, 0x63696370u /* 'cicp' */);
        put_be32(ent + 4u, cicp_off);
        put_be32(ent + 8u, 12u);
        uint8_t *tag = buf + cicp_off;
        put_be32(tag + 0u, 0x63696370u /* 'cicp' */);
        put_be32(tag + 4u, 0u);
        tag[8] = primaries;
        tag[9] = transfer;
        tag[10] = matrix;
        tag[11] = full_range;
    }
    return total;
}

static void test_icc_cicp_parser(void) {
    uint8_t buf[1024];
    size_t n = 0u;

    /* Valid HDR10 PQ, extended-linear sRGB/P3/BT.2020, and SDR profiles. */
    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 9u, 16u, 0u, 1u);
    CHECK("icc cicp BT.2100 PQ", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_ITUR_2100_PQ);

    n = build_icc_with_cicp(buf, sizeof buf, 2u, 1, 1u, 8u, 0u, 1u);
    CHECK("icc cicp ExtLinear sRGB (non-first tag)",
          garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_EXT_LINEAR_SRGB);

    n = build_icc_with_cicp(buf, sizeof buf, 3u, 1, 12u, 8u, 0u, 1u);
    CHECK("icc cicp ExtLinear Display P3",
          garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_EXT_LINEAR_DISPLAY_P3);

    n = build_icc_with_cicp(buf, sizeof buf, 1u, 1, 9u, 8u, 0u, 1u);
    CHECK("icc cicp ExtLinear BT.2020",
          garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_EXT_LINEAR_ITUR_2020);

    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 1u, 13u, 0u, 1u);
    CHECK("icc cicp SDR sRGB", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_SDR);
    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 12u, 13u, 0u, 1u);
    CHECK("icc cicp SDR Display P3", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_SDR);
    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 9u, 1u, 0u, 1u);
    CHECK("icc cicp SDR BT.2020/709", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_SDR);

    /* Fail-closed on HLG (transfer=18), non-linear/unknown transfers, wrong primaries, non-RGB, narrow range. */
    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 9u, 18u, 0u, 1u);
    CHECK("icc cicp HLG fails closed", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);
    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 1u, 16u, 0u, 1u);
    CHECK("icc cicp PQ with sRGB primaries fails closed", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);
    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 9u, 4u, 0u, 1u);
    CHECK("icc cicp gamma-ext/unknown transfer fails closed", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);
    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 2u, 8u, 0u, 1u);
    CHECK("icc cicp unspecified primaries fails closed", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);
    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 9u, 16u, 9u, 1u);
    CHECK("icc cicp non-RGB matrix fails closed", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);
    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 9u, 16u, 0u, 0u);
    CHECK("icc cicp narrow range fails closed", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);

    /* EDID ICC v2.1.0 RGB display profile (13 tags, no 'cicp') maps to GARNET_CS_SDR:
     * 'RGhA'/'w30r' extended-range surfaces run sRGB EOTF -> PQ, while 'l10r' scanout surfaces
     * (already BT.2020 ST.2084 PQ-encoded by CoreDisplay under HDR10) pass through via RAW_COPY
     * to prevent Double-PQ crushing 203 nits (594/1023) down to ~60 nits (468/1023). */
    n = build_icc_with_cicp(buf, sizeof buf, 13u, 0, 0u, 0u, 0u, 0u);
    put_be32(buf + 8u,  0x02100000u); /* ICC v2.1.0 */
    put_be32(buf + 12u, 0x6D6E7472u); /* 'mntr' */
    put_be32(buf + 16u, 0x52474220u); /* 'RGB ' */
    const garnet_colorspace_t edid_cs = garnet_hdr_parse_icc_profile(buf, n);
    CHECK("icc v2.1.0 RGB without cicp routes RGhA/w30r via sRGB->PQ and l10r via RAW_COPY (no Double-PQ)",
          edid_cs == GARNET_CS_SDR &&
          garnet_scan_classify(10u, 1u, RDNA4S_FOURCC_RGHA, edid_cs) == GARNET_SCAN_COMPUTE_SRGB_PQ_FP16 &&
          garnet_scan_classify(10u, 1u, RDNA4S_FOURCC_W30R, edid_cs) == GARNET_SCAN_COMPUTE_SRGB_PQ_W30R &&
          garnet_scan_classify(10u, 1u, RDNA4S_FOURCC_L10R, edid_cs) == GARNET_SCAN_RAW_COPY &&
          garnet_scan_classify(10u, 1u, RDNA4S_FOURCC_L10R, GARNET_CS_EXT_SRGB) == GARNET_SCAN_COMPUTE_SRGB_PQ_L10R &&
          garnet_scan_classify(10u, 1u, RDNA4S_FOURCC_L10R, GARNET_CS_UNKNOWN) == GARNET_SCAN_REJECT);

    /* Non-RGB ICC v2 ('CMYK'), ICC v5 without 'cicp', zeroed header, and corrupt tag table fail closed;
     * standard ICC v4.x RGB profiles without 'cicp' (e.g. Display P3 / ColorSync) map to GARNET_CS_SDR. */
    put_be32(buf + 16u, 0x434D594Bu); /* 'CMYK' */
    CHECK("icc v2 CMYK without cicp fails closed", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);
    put_be32(buf + 16u, 0x52474220u);
    put_be32(buf + 8u,  0x04400000u); /* ICC v4.4 RGB without cicp */
    const garnet_colorspace_t icc4_cs = garnet_hdr_parse_icc_profile(buf, n);
    CHECK("icc v4 RGB without cicp maps to GARNET_CS_SDR (RGhA sRGB->PQ, l10r HDR10 RAW_COPY)",
          icc4_cs == GARNET_CS_SDR &&
          garnet_scan_classify(10u, 1u, RDNA4S_FOURCC_RGHA, icc4_cs) == GARNET_SCAN_COMPUTE_SRGB_PQ_FP16 &&
          garnet_scan_classify(10u, 1u, RDNA4S_FOURCC_L10R, icc4_cs) == GARNET_SCAN_RAW_COPY &&
          garnet_scan_classify(8u, 0u, RDNA4S_FOURCC_RGHA, icc4_cs) == GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8);
    put_be32(buf + 16u, 0x434D594Bu); /* ICC v4 CMYK still fails closed */
    CHECK("icc v4 CMYK without cicp fails closed", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);
    put_be32(buf + 16u, 0x52474220u);
    put_be32(buf + 8u,  0x05000000u); /* ICC v5 without cicp fails closed */
    CHECK("icc v5 without cicp fails closed", garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);
    put_be32(buf + 8u,  0x02100000u);
    put_be32(buf + 136u, 0xFFFFFFF0u); /* corrupt tag offset */
    CHECK("icc v2 without cicp and corrupt tag offset fails closed",
          garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);
    n = build_icc_with_cicp(buf, sizeof buf, 13u, 0, 0u, 0u, 0u, 0u);
    CHECK("icc zeroed version/cs without cicp fails closed",
          garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);

    /* Truncated / corrupt / overflow header & tag bounds all fail closed cleanly. */
    CHECK("icc NULL / short fails closed",
          garnet_hdr_parse_icc_profile(NULL, 0u) == GARNET_CS_UNKNOWN &&
          garnet_hdr_parse_icc_profile(buf, 131u) == GARNET_CS_UNKNOWN);

    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 9u, 16u, 0u, 1u);
    CHECK("icc truncated buffer (len < prof_size) fails closed",
          garnet_hdr_parse_icc_profile(buf, n - 1u) == GARNET_CS_UNKNOWN);

    buf[36] = 'X'; /* corrupt 'acsp' magic */
    CHECK("icc corrupt acsp magic fails closed",
          garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);

    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 9u, 16u, 0u, 1u);
    put_be32(buf + 128u, 2000u); /* excessive tag count */
    CHECK("icc excessive tag count fails closed",
          garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);

    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 9u, 16u, 0u, 1u);
    put_be32(buf + 136u, 0xFFFFFFF0u); /* overflowing tag offset */
    CHECK("icc overflowing cicp offset fails closed",
          garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);

    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 9u, 16u, 0u, 1u);
    put_be32(buf + 140u, 11u); /* cicp size < 12 */
    CHECK("icc short cicp tag fails closed",
          garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);

    n = build_icc_with_cicp(buf, sizeof buf, 0u, 1, 9u, 16u, 0u, 1u);
    put_be32(buf + 148u, 1u); /* non-zero reserved field */
    CHECK("icc non-zero cicp reserved fails closed",
          garnet_hdr_parse_icc_profile(buf, n) == GARNET_CS_UNKNOWN);
}

static void test_scanout_health_state_machine(void) {
    garnet_scan_health_t h;
    garnet_scan_health_reset(&h);
    const uint64_t t0 = UINT64_C(1000000000);

    CHECK("RDNA4N_SCANQ_DUAL_SAME_GEOM and DUAL_ACTIVE match bits 9 and 10",
          RDNA4N_SCANQ_DUAL_SAME_GEOM == (1u << 9) &&
          RDNA4N_SCANQ_DUAL_ACTIVE == (1u << 10));
    CHECK("fresh health allows acquire and disallows keepalive before first present",
          garnet_scan_health_can_acquire(&h, t0) == 1 &&
          garnet_scan_health_allow_keepalive(&h) == 0);

    /* Acquire -> keepalive stays off until a frame actually presents cleanly. */
    garnet_scan_health_on_acquire(&h);
    CHECK("post-acquire before present_ok keeps keepalive off",
          garnet_scan_health_allow_keepalive(&h) == 0 && h.consec_rejects == 0u);

    /* First valid present enables keepalive during legitimate static desktop idle. */
    garnet_scan_health_on_present_ok(&h);
    CHECK("static desktop idle after present_ok enables keepalive",
          garnet_scan_health_allow_keepalive(&h) == 1 && h.consec_rejects == 0u && h.last_present_ok == 1u);

    /* Single reject stops keepalive immediately; subsequent good present resets counter & re-enables keepalive. */
    CHECK("reject #1 stops keepalive without releasing yet",
          garnet_scan_health_note_reject(&h) == 0 &&
          h.consec_rejects == 1u &&
          garnet_scan_health_allow_keepalive(&h) == 0);
    garnet_scan_health_on_present_ok(&h);
    CHECK("good present resets consec_rejects and re-enables keepalive",
          h.consec_rejects == 0u && garnet_scan_health_allow_keepalive(&h) == 1);

    /* 3 consecutive rejects trigger bounded release with 250 ms cooldown. */
    CHECK("3 consecutive rejects hit release threshold",
          garnet_scan_health_note_reject(&h) == 0 &&
          garnet_scan_health_note_reject(&h) == 0 &&
          garnet_scan_health_note_reject(&h) == 1 &&
          h.consec_rejects == GARNET_SCAN_MAX_CONSEC_REJECTS &&
          garnet_scan_health_allow_keepalive(&h) == 0);

    garnet_scan_health_begin_release(&h);
    CHECK("releasing blocks keepalive, re-acquire, and re-enables VS flush",
          garnet_scan_health_allow_keepalive(&h) == 0 &&
          garnet_scan_health_can_acquire(&h, t0) == 0 &&
          garnet_scan_surface_needs_vs_flush(1, &h, GARNET_SCAN_RAW_COPY, 1) == 1);

    garnet_scan_health_on_release(&h, t0, GARNET_SCAN_REACQUIRE_COOLDOWN_NS);
    CHECK("250 ms cooldown enforced before re-acquire",
          garnet_scan_health_can_acquire(&h, t0) == 0 &&
          garnet_scan_health_can_acquire(&h, t0 + UINT64_C(249999999)) == 0 &&
          garnet_scan_health_can_acquire(&h, t0 + GARNET_SCAN_REACQUIRE_COOLDOWN_NS) == 1);

    /* Dual-display surface-aware VS flush & DUAL_SAME_GEOM decline. */
    garnet_scan_health_on_acquire(&h);
    garnet_scan_health_on_present_ok(&h);
    CHECK("surface-aware flush: Display 0 eligible skips flush, Display 1 & rejected always flush",
          garnet_scan_surface_needs_vs_flush(1, &h, GARNET_SCAN_RAW_COPY, 1) == 0 &&
          garnet_scan_surface_needs_vs_flush(1, &h, GARNET_SCAN_COMPUTE_SDR_W30R, 1) == 0 &&
          garnet_scan_surface_needs_vs_flush(1, &h, GARNET_SCAN_RAW_COPY, 0) == 1 &&
          garnet_scan_surface_needs_vs_flush(1, &h, GARNET_SCAN_REJECT, 1) == 1 &&
          garnet_scan_surface_needs_vs_flush(0, &h, GARNET_SCAN_RAW_COPY, 1) == 1);

    garnet_scan_health_note_dual_same_geom(&h, t0, GARNET_SCAN_REACQUIRE_COOLDOWN_NS);
    CHECK("DUAL_SAME_GEOM disables keepalive, re-enables VS flush, and cools down re-probe",
          h.dual_same_geom == 1u &&
          garnet_scan_health_allow_keepalive(&h) == 0 &&
          garnet_scan_surface_needs_vs_flush(1, &h, GARNET_SCAN_RAW_COPY, 1) == 1 &&
          garnet_scan_health_can_acquire(&h, t0 + UINT64_C(100000000)) == 0 &&
          garnet_scan_health_can_acquire(&h, t0 + GARNET_SCAN_REACQUIRE_COOLDOWN_NS) == 1);

    /* 250 ms 'l10r' absence unlatch applies identically to SDR 10-bit and HDR10. */
    CHECK("l10r 250 ms absence unlatch boundaries",
          garnet_scan_should_unlatch_l10r(t0 + UINT64_C(249999999), t0, GARNET_SCAN_L10R_UNLATCH_NS) == 0 &&
          garnet_scan_should_unlatch_l10r(t0 + GARNET_SCAN_L10R_UNLATCH_NS, t0, GARNET_SCAN_L10R_UNLATCH_NS) == 1 &&
          garnet_scan_should_unlatch_l10r(t0 - 1ull, t0, GARNET_SCAN_L10R_UNLATCH_NS) == 0 &&
          garnet_scan_should_unlatch_l10r(t0, 0ull, GARNET_SCAN_L10R_UNLATCH_NS) == 1);

    /* Dual-display different-geometry isolation via RDNA4N_SCANQ_DUAL_ACTIVE:
     * Display 1 surfaces never poison Display 0 consec_rejects or keepalive,
     * while single-display or Display 0 same-geometry rejects still count. */
    garnet_scan_health_reset(&h);
    garnet_scan_health_on_acquire(&h);
    garnet_scan_health_on_present_ok(&h);
    CHECK("single-display mismatch is not secondary",
          garnet_scan_health_is_secondary_surface(&h, 2560u, 1440u, 3840u, 2160u) == 0);
    garnet_scan_health_set_dual_active(&h, 1);
    CHECK("dual_active classifies Display 1 geometry as secondary and Display 0 geometry as primary",
          garnet_scan_health_is_secondary_surface(&h, 2560u, 1440u, 3840u, 2160u) == 1 &&
          garnet_scan_health_is_secondary_surface(&h, 1920u, 1080u, 2560u, 1440u) == 1 &&
          garnet_scan_health_is_secondary_surface(&h, 3840u, 2160u, 3840u, 2160u) == 0);
    /* Repeated Display 1 frames leave Display 0 consec_rejects == 0 and keepalive active,
     * while still requiring synchronous VS flush for Display 1. */
    for (unsigned i = 0u; i < 6u; ++i) {
        if (!garnet_scan_health_is_secondary_surface(&h, 2560u, 1440u, 3840u, 2160u)) {
            (void)garnet_scan_health_note_in_cb_reject(&h, 500u + i);
        }
    }
    CHECK("Display 1 activity preserves Display 0 keepalive and consec_rejects == 0 while flushing Display 1",
          h.consec_rejects == 0u &&
          garnet_scan_health_allow_keepalive(&h) == 1 &&
          garnet_scan_surface_needs_vs_flush(1, &h, GARNET_SCAN_RAW_COPY, 0) == 1 &&
          garnet_scan_surface_needs_vs_flush(1, &h, GARNET_SCAN_RAW_COPY, 1) == 0);
    garnet_scan_health_on_release(&h, t0, GARNET_SCAN_REACQUIRE_COOLDOWN_NS);
    garnet_scan_health_on_acquire(&h);
    CHECK("dual_active topology flag survives release/acquire until updated from scanQuery",
          h.dual_active == 1u);

    /* record_in_cb -> try_present single-frame reject deduplication (sequential & pipelined). */
    garnet_scan_health_reset(&h);
    garnet_scan_health_on_acquire(&h);
    garnet_scan_health_on_present_ok(&h);
    CHECK("sequential Frame 1 commit+retire counts once",
          garnet_scan_health_note_in_cb_reject(&h, 101u) == 0 && h.consec_rejects == 1u &&
          garnet_scan_health_note_try_present_reject(&h, 101u) == 0 && h.consec_rejects == 1u);
    CHECK("sequential Frame 2 commit+retire counts once (does not release early)",
          garnet_scan_health_note_in_cb_reject(&h, 102u) == 0 && h.consec_rejects == 2u &&
          garnet_scan_health_note_try_present_reject(&h, 102u) == 0 && h.consec_rejects == 2u);
    CHECK("sequential Frame 3 commit reaches exact threshold 3 and triggers release",
          garnet_scan_health_note_in_cb_reject(&h, 103u) == 1 && h.consec_rejects == 3u);

    garnet_scan_health_on_present_ok(&h);
    CHECK("on_present_ok clears consec_rejects and pending in_cb_reject_cnt",
          h.consec_rejects == 0u && h.in_cb_reject_cnt == 0u);
    CHECK("pipelined 2-CB swapchain (201, 202) retires do not double-count before Frame 3",
          garnet_scan_health_note_in_cb_reject(&h, 201u) == 0 &&
          garnet_scan_health_note_in_cb_reject(&h, 202u) == 0 &&
          h.consec_rejects == 2u &&
          garnet_scan_health_note_try_present_reject(&h, 201u) == 0 &&
          garnet_scan_health_note_try_present_reject(&h, 202u) == 0 &&
          h.consec_rejects == 2u &&
          garnet_scan_health_note_in_cb_reject(&h, 203u) == 1 &&
          h.consec_rejects == 3u);

    garnet_scan_health_on_present_ok(&h);
    CHECK("direct try_present without record_in_cb counts 3 frames normally",
          garnet_scan_health_note_try_present_reject(&h, 301u) == 0 && h.consec_rejects == 1u &&
          garnet_scan_health_note_try_present_reject(&h, 302u) == 0 && h.consec_rejects == 2u &&
          garnet_scan_health_note_try_present_reject(&h, 303u) == 1 && h.consec_rejects == 3u);

    /* AFK Aerial / lockscreen unhealthy keepalive release: 1..2 rejects or post-acquire
     * zero-present stall must release HUBP0 cleanly after 2 ticks (~2 s) instead of freezing
     * for 5 s until the kernel kIdleNs watchdog forces permanent GM_SCANOUT_OFF. */
    garnet_scan_health_reset(&h);
    garnet_scan_health_on_acquire(&h);
    CHECK("post-acquire with 0 presents releases cleanly on 2nd unhealthy keepalive tick",
          garnet_scan_health_note_unhealthy_tick(&h) == 0 && h.unhealthy_ticks == 1u &&
          garnet_scan_health_note_unhealthy_tick(&h) == 1 && h.unhealthy_ticks == 2u);
    garnet_scan_health_on_release(&h, t0, GARNET_SCAN_REACQUIRE_COOLDOWN_NS);
    CHECK("on_release clears unhealthy_ticks and stays recoverable after cooldown",
          h.unhealthy_ticks == 0u &&
          garnet_scan_health_can_acquire(&h, t0 + GARNET_SCAN_REACQUIRE_COOLDOWN_NS) == 1);

    garnet_scan_health_on_acquire(&h);
    garnet_scan_health_on_present_ok(&h);
    CHECK("healthy static idle never trips unhealthy keepalive tick",
          garnet_scan_health_note_unhealthy_tick(&h) == 0 &&
          garnet_scan_health_note_unhealthy_tick(&h) == 0 &&
          h.unhealthy_ticks == 0u);
    CHECK("single unresolved reject releases on 2nd tick, while recovery resets ticks",
          garnet_scan_health_note_reject(&h) == 0 &&
          garnet_scan_health_note_unhealthy_tick(&h) == 0 && h.unhealthy_ticks == 1u);
    garnet_scan_health_on_present_ok(&h);
    CHECK("good present clears unhealthy_ticks after transient reject",
          h.unhealthy_ticks == 0u && garnet_scan_health_allow_keepalive(&h) == 1);
    CHECK("2 rejects followed by idle releases cleanly on 2nd tick",
          garnet_scan_health_note_reject(&h) == 0 &&
          garnet_scan_health_note_reject(&h) == 0 &&
          garnet_scan_health_note_unhealthy_tick(&h) == 0 &&
          garnet_scan_health_note_unhealthy_tick(&h) == 1);

    /* Live HUBP pixel format change while ACTIVE requires slot rebind, never in-place mutation. */
    CHECK("live_fmt_needs_rebind enforces rebind only when ACTIVE and format changes",
          garnet_scan_live_fmt_needs_rebind(1, RDNA4N_SCAN_FMT_ARGB2101010, RDNA4N_SCAN_FMT_ARGB8888) == 1 &&
          garnet_scan_live_fmt_needs_rebind(1, RDNA4N_SCAN_FMT_ARGB8888, RDNA4N_SCAN_FMT_ARGB2101010) == 1 &&
          garnet_scan_live_fmt_needs_rebind(1, RDNA4N_SCAN_FMT_ARGB2101010, RDNA4N_SCAN_FMT_ARGB2101010) == 0 &&
          garnet_scan_live_fmt_needs_rebind(0, RDNA4N_SCAN_FMT_ARGB2101010, RDNA4N_SCAN_FMT_ARGB8888) == 0);
}

static void test_scanout_pixel_format_validation(void) {
    /* Valid exact matches across SDR, 10-bit, FP16, and XR formats. */
    CHECK("BGRA matches BGRA8Unorm and BGRA8Unorm_sRGB",
          garnet_scan_mtl_fmt_matches_fourcc(RDNA4S_FOURCC_BGRA, GARNET_MTL_PF_BGRA8_UNORM) == 1 &&
          garnet_scan_mtl_fmt_matches_fourcc(RDNA4S_FOURCC_BGRA, GARNET_MTL_PF_BGRA8_UNORM_SRGB) == 1);
    CHECK("l10r matches BGR10A2Unorm",
          garnet_scan_mtl_fmt_matches_fourcc(RDNA4S_FOURCC_L10R, GARNET_MTL_PF_BGR10A2_UNORM) == 1);
    CHECK("RGhA matches RGBA16Float",
          garnet_scan_mtl_fmt_matches_fourcc(RDNA4S_FOURCC_RGHA, GARNET_MTL_PF_RGBA16_FLOAT) == 1);
    CHECK("w30r matches BGR10_XR and BGR10_XR_sRGB",
          garnet_scan_mtl_fmt_matches_fourcc(RDNA4S_FOURCC_W30R, GARNET_MTL_PF_BGR10_XR) == 1 &&
          garnet_scan_mtl_fmt_matches_fourcc(RDNA4S_FOURCC_W30R, GARNET_MTL_PF_BGR10_XR_SRGB) == 1);

    /* Fail-closed rejections: cross-format mismatch, unknown fourcc, non-identity swizzle. */
    CHECK("cross-format BGR10A2 vs BGRA and BGRA8 vs l10r rejected",
          garnet_scan_mtl_fmt_matches_fourcc(RDNA4S_FOURCC_BGRA, GARNET_MTL_PF_BGR10A2_UNORM) == 0 &&
          garnet_scan_mtl_fmt_matches_fourcc(RDNA4S_FOURCC_L10R, GARNET_MTL_PF_BGRA8_UNORM) == 0 &&
          garnet_scan_mtl_fmt_matches_fourcc(RDNA4S_FOURCC_L10R, GARNET_MTL_PF_RGBA16_FLOAT) == 0 &&
          garnet_scan_mtl_fmt_matches_fourcc(RDNA4S_FOURCC_RGHA, GARNET_MTL_PF_BGR10A2_UNORM) == 0 &&
          garnet_scan_mtl_fmt_matches_fourcc(0x31323334u, GARNET_MTL_PF_BGRA8_UNORM) == 0);
    CHECK("in-CB texture validation requires BOTH identity swizzle and matching format",
          garnet_scan_in_cb_tex_valid(RDNA4S_FOURCC_BGRA, GARNET_MTL_PF_BGRA8_UNORM, 1) == 1 &&
          garnet_scan_in_cb_tex_valid(RDNA4S_FOURCC_BGRA, GARNET_MTL_PF_BGRA8_UNORM, 0) == 0 &&
          garnet_scan_in_cb_tex_valid(RDNA4S_FOURCC_BGRA, GARNET_MTL_PF_BGR10A2_UNORM, 1) == 0 &&
          garnet_scan_in_cb_tex_valid(RDNA4S_FOURCC_L10R, GARNET_MTL_PF_BGR10A2_UNORM, 1) == 1 &&
          garnet_scan_in_cb_tex_valid(RDNA4S_FOURCC_L10R, GARNET_MTL_PF_BGR10A2_UNORM, 0) == 0);
}

static void test_display_mode_transition_simulation(void) {
    /* End-to-end display mode transition simulation:
     * 10-bpc HDR10 ('l10r' EDID ICC v2/v4 + 'RGhA' ext-linear) ->
     * 8-bpc SDR ARGB8888 (live format rebind + transient 'RGhA' -> BGRA8) ->
     * 10-bpc SDR ('l10r' RAW_COPY + bit-exact 'BGRA' mode 2) ->
     * 10-bpc HDR10 ('BGRA' Bayer mode 10 + HLG/unknown fail-closed release). */
    uint8_t icc2[512], icc4[512], iccHlg[512];
    const size_t n2 = build_icc_with_cicp(icc2, sizeof icc2, 13u, 0, 0u, 0u, 0u, 0u);
    put_be32(icc2 + 8u,  0x02100000u); /* ICC v2.1.0 */
    put_be32(icc2 + 12u, 0x6D6E7472u); /* 'mntr' */
    put_be32(icc2 + 16u, 0x52474220u); /* 'RGB ' */

    const size_t n4 = build_icc_with_cicp(icc4, sizeof icc4, 13u, 0, 0u, 0u, 0u, 0u);
    put_be32(icc4 + 8u,  0x04400000u); /* ICC v4.4.0 */
    put_be32(icc4 + 12u, 0x6D6E7472u); /* 'mntr' */
    put_be32(icc4 + 16u, 0x52474220u); /* 'RGB ' */

    const size_t nHlg = build_icc_with_cicp(iccHlg, sizeof iccHlg, 0u, 1, 9u, 18u, 0u, 1u);

    const garnet_colorspace_t cs2 = garnet_hdr_parse_icc_profile(icc2, n2);
    const garnet_colorspace_t cs4 = garnet_hdr_parse_icc_profile(icc4, n4);
    const garnet_colorspace_t csHlg = garnet_hdr_parse_icc_profile(iccHlg, nHlg);
    const garnet_colorspace_t csLinP3 = garnet_hdr_parse_colorspace_name("kCGColorSpaceExtendedLinearDisplayP3");

    garnet_hdr_pq_pc_t pc;
    garnet_scan_health_t h;
    garnet_scan_health_reset(&h);
    garnet_scan_health_on_acquire(&h);

    /* Step 1: 10-bpc HDR10 — EDID ICC v2/v4 'l10r' passes through RAW_COPY; ext-linear 'RGhA' -> COMPUTE_PQ_FP16. */
    CHECK("sim step 1: 10-bpc HDR10 routes EDID ICC v2/v4 l10r via RAW_COPY and ext-linear RGhA via COMPUTE_PQ_FP16",
          cs2 == GARNET_CS_SDR && cs4 == GARNET_CS_SDR && csLinP3 == GARNET_CS_EXT_LINEAR_DISPLAY_P3 &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB2101010, 1u, RDNA4S_FOURCC_L10R, cs2) == GARNET_SCAN_RAW_COPY &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB2101010, 1u, RDNA4S_FOURCC_L10R, cs4) == GARNET_SCAN_RAW_COPY &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB2101010, 1u, RDNA4S_FOURCC_RGHA, csLinP3) == GARNET_SCAN_COMPUTE_PQ_FP16 &&
          garnet_hdr_pq_fill_pc_ex(&pc, GARNET_SCAN_COMPUTE_PQ_FP16, csLinP3, 2560u, 1440u, 2560u * 8u, 2560u * 4u, 0u, 203.0f, 1u) == 1 &&
          pc.mode == GARNET_HDR_PQ_MODE_FP16);
    garnet_scan_health_on_present_ok(&h);

    /* Step 2: Live downgrade 10-bpc -> 8-bpc SDR triggers rebind; transient 'RGhA' converts via SDR_FP16_BGRA8. */
    CHECK("sim step 2: live 10->8 downgrade requires rebind and routes RGhA via COMPUTE_SDR_FP16_BGRA8",
          garnet_scan_live_fmt_needs_rebind(1, RDNA4N_SCAN_FMT_ARGB2101010, RDNA4N_SCAN_FMT_ARGB8888) == 1 &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB8888, 0u, RDNA4S_FOURCC_RGHA, cs4) == GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8 &&
          garnet_hdr_pq_fill_pc_ex(&pc, GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8, cs4, 1920u, 1080u, 1920u * 8u, 1920u * 4u, 0u, 0.0f, 0u) == 1 &&
          pc.mode == GARNET_HDR_PQ_MODE_SDR_FP16_BGRA8 &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB8888, 0u, RDNA4S_FOURCC_RGHA, csLinP3) == GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8 &&
          garnet_hdr_pq_fill_pc_ex(&pc, GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8, csLinP3, 1920u, 1080u, 1920u * 8u, 1920u * 4u, 0u, 0.0f, 0u) == 1 &&
          pc.mode == GARNET_HDR_PQ_MODE_SDR_LIN_FP16_BGRA8 &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB8888, 0u, RDNA4S_FOURCC_BGRA, cs2) == GARNET_SCAN_RAW_COPY &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB8888, 0u, RDNA4S_FOURCC_L10R, cs2) == GARNET_SCAN_REJECT);

    /* Step 3: Upgrade back to 10-bpc SDR — 'l10r' RAW_COPY, 'BGRA' bit-exact SDR mode 2, 'RGhA' SDR_FP16. */
    CHECK("sim step 3: 8->10 SDR upgrade routes l10r RAW_COPY and BGRA bit-exact mode 2",
          garnet_scan_live_fmt_needs_rebind(1, RDNA4N_SCAN_FMT_ARGB8888, RDNA4N_SCAN_FMT_ARGB2101010) == 1 &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB2101010, 0u, RDNA4S_FOURCC_L10R, cs2) == GARNET_SCAN_RAW_COPY &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB2101010, 0u, RDNA4S_FOURCC_BGRA, cs2) == GARNET_SCAN_BGRA_TO_L10R &&
          garnet_hdr_pq_fill_pc_ex(&pc, GARNET_SCAN_BGRA_TO_L10R, cs2, 3840u, 2160u, 3840u * 4u, 3840u * 4u, 0u, 0.0f, 0u) == 1 &&
          pc.mode == GARNET_HDR_PQ_MODE_BGRA8_TO_L10R &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB2101010, 0u, RDNA4S_FOURCC_RGHA, csLinP3) == GARNET_SCAN_COMPUTE_SDR_FP16);

    /* Step 4: Re-enter HDR10 — BGRA fallback selects Bayer mode 10; HLG/unknown fails closed and releases after 3 frames. */
    CHECK("sim step 4: HDR10 BGRA fallback uses Bayer mode 10 while HLG/unknown fail closed",
          csHlg == GARNET_CS_UNKNOWN &&
          garnet_hdr_pq_fill_pc_ex(&pc, GARNET_SCAN_BGRA_TO_L10R, GARNET_CS_UNKNOWN, 3840u, 2160u, 3840u * 4u, 3840u * 4u, 0u, 0.0f, 1u) == 1 &&
          pc.mode == GARNET_HDR_PQ_MODE_BGRA8_TO_L10R_HDR &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB2101010, 1u, RDNA4S_FOURCC_L10R, csHlg) == GARNET_SCAN_REJECT &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB2101010, 1u, RDNA4S_FOURCC_RGHA, csHlg) == GARNET_SCAN_REJECT &&
          garnet_scan_classify(RDNA4N_SCAN_FMT_ARGB2101010, 1u, RDNA4S_FOURCC_W30R, csHlg) == GARNET_SCAN_REJECT &&
          garnet_scan_health_note_in_cb_reject(&h, 901u) == 0 &&
          garnet_scan_health_note_in_cb_reject(&h, 902u) == 0 &&
          garnet_scan_health_note_in_cb_reject(&h, 903u) == 1);
}

int main(void) {
    test_st2084_goldens();
    test_primaries_matrices();
    test_srgb_eotf_oetf_and_sdr_goldens();
    test_w30r_and_f16();
    test_bgra8_to_l10r_goldens();
    test_classify_truth_table();
    test_icc_cicp_parser();
    test_geom_and_push_constants();
    test_embedded_spv_sanity();
    test_scanout_health_state_machine();
    test_scanout_pixel_format_validation();
    test_display_mode_transition_simulation();
    printf("test-hdr-pq: %u checks, %u failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
