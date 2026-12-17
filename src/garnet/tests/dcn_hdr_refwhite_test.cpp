// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host ASan+UBSan regression suite for dcn_hdr_refwhite_pure.h (boot-arg clamping,
// UserClient ABI validation, CTA/metadata peak resolution, 16-notch slider mapping,
// and per-head PolicyTable precedence).

#include "dcn/dcn_hdr_refwhite_pure.h"

#include <cstdio>
#include <cstdint>

namespace {

int gChecks = 0;
int gFailures = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        ++gChecks;                                                                 \
        if (!(cond)) {                                                             \
            ++gFailures;                                                           \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        }                                                                          \
    } while (0)

void testBootArgAndRequestValidation() {
    using namespace rdna4hdr;

    CHECK(boot_arg_refwhite_nits(false, 350u) == 0u, "absent boot-arg yields 0 (default 203)");
    CHECK(boot_arg_refwhite_nits(true, 0u) == 0u, "boot-arg 0 yields 0 (default 203)");
    CHECK(boot_arg_refwhite_nits(true, 40u) == 80u, "boot-arg <80 clamps to 80");
    CHECK(boot_arg_refwhite_nits(true, 203u) == 203u, "boot-arg 203 preserved");
    CHECK(boot_arg_refwhite_nits(true, 350u) == 350u, "boot-arg 350 preserved");
    CHECK(boot_arg_refwhite_nits(true, 2500u) == 1000u, "boot-arg >1000 clamps to 1000");

    CHECK(boot_arg_hdr_slider_mode(false, 0u) == RDNA4_HDR_SLIDER_MODE_AUTO,
          "slider mode defaults to AUTO (1) when absent");
    CHECK(boot_arg_hdr_slider_mode(true, 0u) == RDNA4_HDR_SLIDER_MODE_OFF,
          "slider mode OFF for =0 kill-switch");
    CHECK(boot_arg_hdr_slider_mode(true, 1u) == RDNA4_HDR_SLIDER_MODE_AUTO,
          "slider mode AUTO for =1");
    CHECK(boot_arg_hdr_slider_mode(true, 2u) == RDNA4_HDR_SLIDER_MODE_FORCE,
          "slider mode FORCE for =2");
    CHECK(boot_arg_hdr_slider_mode(true, 9u) == RDNA4_HDR_SLIDER_MODE_AUTO,
          "unknown non-zero slider mode falls back safely to AUTO");
    CHECK(boot_arg_hdr_slider_enabled(false, 0u), "slider defaults ON when absent");
    CHECK(boot_arg_hdr_slider_enabled(true, 1u), "slider ON for =1");
    CHECK(boot_arg_hdr_slider_enabled(true, 2u), "slider ON for =2 force");
    CHECK(!boot_arg_hdr_slider_enabled(true, 0u), "slider OFF for =0 kill-switch");
    CHECK(!boot_arg_hdr_slider_forced(false, 0u), "slider not forced when absent");
    CHECK(!boot_arg_hdr_slider_forced(true, 1u), "slider not forced for =1");
    CHECK(boot_arg_hdr_slider_forced(true, 2u), "slider forced for =2");

    RDNA4HdrRefWhiteRequest req {};
    req.version = RDNA4_HDR_REFWHITE_ABI_VERSION;
    req.display_index = RDNA4_HDR_REFWHITE_DISP_ALL;
    req.ref_white_nits = 350u;
    req.flags = 0u;
    CHECK(validate_uc_request(req), "valid ALL display 350-nit request passes");

    req.ref_white_nits = 0u;
    CHECK(validate_uc_request(req), "valid 0-nit reset request passes");

    req.version = RDNA4_UC_ABI_VERSION;
    req.display_index = 2u;
    req.ref_white_nits = 80u;
    CHECK(validate_uc_request(req), "valid single-display 80-nit request with UC ABI v8 passes");

    req.ref_white_nits = 1000u;
    CHECK(validate_uc_request(req), "valid 1000-nit request passes");

    // Fail-closed invalid inputs.
    req.ref_white_nits = 79u;
    CHECK(!validate_uc_request(req), "79 nits rejected fail-closed");
    req.ref_white_nits = 1001u;
    CHECK(!validate_uc_request(req), "1001 nits rejected fail-closed");
    req.ref_white_nits = 300u;
    req.display_index = 4u;
    CHECK(!validate_uc_request(req), "display index 4 rejected fail-closed");
    req.display_index = 0u;
    req.flags = 1u;
    CHECK(!validate_uc_request(req), "non-zero reserved flags rejected fail-closed");
    req.flags = 0u;
    req.version = 99u;
    CHECK(!validate_uc_request(req), "unknown ABI version rejected fail-closed");
}

void testPeakLuminanceAndSliderMapping() {
    using namespace rdna4hdr;

    // CTA-861.3 maxLum decoding: 50 * 2^(code/32)
    CHECK(dcn41_hdr_cta_max_lum_to_nits(0u) == 0u, "CTA code 0 means unspecified");
    CHECK(dcn41_hdr_cta_max_lum_to_nits(96u) == 400u, "CTA code 96 decodes to 400 nits");
    CHECK(dcn41_hdr_cta_max_lum_to_nits(128u) == 800u, "CTA code 128 decodes to 800 nits");
    const uint32_t cta1000 = dcn41_hdr_cta_max_lum_to_nits(138u);
    CHECK(cta1000 >= 980u && cta1000 <= 1020u, "CTA code 138 decodes to ~1000 nits");

    // Peak resolution prefers valid metaMaxLum > refWhite, else CTA > refWhite, else 10000.
    CHECK(dcn41_hdr_resolve_peak_nits(1000u, 96u, 350u) == 1000u, "metadata peak overrides CTA");
    CHECK(dcn41_hdr_resolve_peak_nits(0u, 96u, 300u) == 400u, "CTA peak used when metadata absent");
    CHECK(dcn41_hdr_resolve_peak_nits(300u, 96u, 350u) == 400u, "falls back to CTA when meta <= refWhite");
    CHECK(dcn41_hdr_resolve_peak_nits(0u, 0u, 350u) == 10000u, "defaults to 10000 when no peak metadata");

    // Slider max ceiling caps safely at [250..600].
    CHECK(dcn41_hdr_resolve_slider_max_nits(1000u, 0u) == 600u, "1000-nit peak caps slider ceiling at 600");
    CHECK(dcn41_hdr_resolve_slider_max_nits(400u, 0u) == 400u, "400-nit peak keeps slider ceiling at 400");
    CHECK(dcn41_hdr_resolve_slider_max_nits(0u, 0u) == 600u, "unknown peak uses default 600-nit slider ceiling");

    // Slider mapping & 16-notch exact 203-nit anchor across ranges and ceilings.
    const uint16_t maxVals[3] = { 64u, 100u, 1023u };
    const uint32_t ceilings[3] = { 400u, 500u, 600u };
    for (uint16_t mv : maxVals) {
        for (uint32_t ceilNits : ceilings) {
            const uint16_t anchor = slider_anchor_for_range(mv, ceilNits);
            CHECK(anchor > 0u && anchor < mv, "slider anchor lies strictly inside (0, maxVal)");
            CHECK(slider_to_refwhite_nits(0u, mv, ceilNits) == 80u, "slider 0 -> 80 nits");
            CHECK(slider_to_refwhite_nits(anchor, mv, ceilNits) == 203u, "slider anchor -> exact 203 nits");
            CHECK(slider_to_refwhite_nits(mv, mv, ceilNits) == ceilNits, "slider max -> ceiling nits");
            CHECK(refwhite_nits_to_slider(80u, mv, ceilNits) == 0u, "80 nits -> slider 0");
            CHECK(refwhite_nits_to_slider(203u, mv, ceilNits) == anchor, "203 nits -> exact anchor");
            CHECK(refwhite_nits_to_slider(ceilNits, mv, ceilNits) == mv, "ceiling nits -> slider max");

            bool mono = true;
            uint32_t prev = 0u;
            for (uint16_t v = 0u; v <= mv; ++v) {
                const uint32_t cur = slider_to_refwhite_nits(v, mv, ceilNits);
                if (v > 0u && cur < prev) { mono = false; break; }
                prev = cur;
            }
            CHECK(mono, "slider_to_refwhite_nits is monotonic across full slider range");
        }
    }
}

void testPolicyTablePrecedenceAndTelemetry() {
    using namespace rdna4hdr;

    PolicyTable pt {};
    pt.configure_boot(350u, true);
    CHECK(pt.effective_nits(0u) == 350u && pt.effective_nits(1u) == 350u,
          "boot-arg 350 applies to all heads by default");

    pt.note_head_state(0u, true, true, 1000u, 0u);
    pt.note_head_state(1u, true, false, 0u, 96u);
    pt.note_slider_locked(0u, true);
    pt.note_slider_locked(1u, true); // ignored because head 1 is SDR!

    RDNA4HdrRefWhiteState st {};
    pt.fill_uc_state(&st);
    CHECK(st.version == RDNA4_HDR_REFWHITE_ABI_VERSION && st.boot_arg_nits == 350u &&
              st.slider_allowed == 1u && st.head_count == 4u,
          "UC state header reflects boot-arg and slider policy");
    CHECK(st.heads[0].online == 1u && st.heads[0].hdr_active == 1u &&
              st.heads[0].effective_nits == 350u && st.heads[0].peak_nits == 1000u &&
              st.heads[0].slider_max_nits == 600u && st.heads[0].source == RDNA4_HDR_REFWHITE_SRC_BOOTARG &&
              (st.heads[0].flags & RDNA4_HDR_REFWHITE_FLAG_LUT_ACTIVE) != 0u &&
              (st.heads[0].flags & RDNA4_HDR_REFWHITE_FLAG_SLIDER_LOCKED) != 0u,
          "head 0 reports HDR10 LUT active and slider locked");
    CHECK(st.heads[1].online == 1u && st.heads[1].hdr_active == 0u &&
              st.heads[1].slider_max_nits == 400u &&
              (st.heads[1].flags & RDNA4_HDR_REFWHITE_FLAG_LUT_ACTIVE) == 0u &&
              (st.heads[1].flags & RDNA4_HDR_REFWHITE_FLAG_SLIDER_LOCKED) == 0u,
          "head 1 SDR never reports LUT active or slider locked");

    // Live reset (0) on head 0 overrides boot-arg 350 back to 203 BYPASS without touching head 1.
    CHECK(pt.apply_live_set(0u, 0u, RDNA4_HDR_REFWHITE_SRC_LIVE), "live reset on head 0 succeeds");
    pt.fill_uc_state(&st);
    CHECK(st.heads[0].effective_nits == 203u && st.heads[0].configured_nits == 0u &&
              st.heads[0].source == RDNA4_HDR_REFWHITE_SRC_DEFAULT &&
              (st.heads[0].flags & RDNA4_HDR_REFWHITE_FLAG_LUT_ACTIVE) == 0u,
          "live reset on head 0 forces 203 BYPASS even when boot-arg was 350");
    CHECK(st.heads[1].effective_nits == 350u && st.heads[1].source == RDNA4_HDR_REFWHITE_SRC_BOOTARG,
          "head 1 retains boot-arg 350 independently");

    // Slider move on head 0 records SRC_SLIDER.
    CHECK(pt.apply_live_set(0u, 280u, RDNA4_HDR_REFWHITE_SRC_SLIDER), "slider set 280 on head 0");
    pt.fill_uc_state(&st);
    CHECK(st.heads[0].effective_nits == 280u && st.heads[0].source == RDNA4_HDR_REFWHITE_SRC_SLIDER &&
              (st.heads[0].flags & RDNA4_HDR_REFWHITE_FLAG_LUT_ACTIVE) != 0u,
          "slider update sets SRC_SLIDER and LUT_ACTIVE");

    // Force slider mode (=2) exposes slider_allowed=2 and SLIDER_FORCED without spoofing SLIDER_LOCKED.
    PolicyTable ptForce {};
    ptForce.configure_boot(0u, RDNA4_HDR_SLIDER_MODE_FORCE);
    ptForce.note_head_state(0u, true, true, 1000u, 0u);
    CHECK(ptForce.slider_allowed() && ptForce.slider_forced(), "force mode reports allowed and forced");
    ptForce.fill_uc_state(&st);
    CHECK(st.slider_allowed == RDNA4_HDR_SLIDER_MODE_FORCE &&
              (st.heads[0].flags & RDNA4_HDR_REFWHITE_FLAG_SLIDER_ENABLED) != 0u &&
              (st.heads[0].flags & RDNA4_HDR_REFWHITE_FLAG_SLIDER_FORCED) != 0u &&
              (st.heads[0].flags & RDNA4_HDR_REFWHITE_FLAG_SLIDER_LOCKED) == 0u,
          "force mode sets SLIDER_FORCED cleanly without spoofing physical SLIDER_LOCKED");

    PolicyTable ptOff {};
    ptOff.configure_boot(0u, RDNA4_HDR_SLIDER_MODE_OFF);
    ptOff.fill_uc_state(&st);
    CHECK(!ptOff.slider_allowed() && !ptOff.slider_forced() && st.slider_allowed == 0u &&
              (st.heads[0].flags & (RDNA4_HDR_REFWHITE_FLAG_SLIDER_ENABLED |
                                    RDNA4_HDR_REFWHITE_FLAG_SLIDER_FORCED)) == 0u,
          "disabled slider mode clears SLIDER_ENABLED and SLIDER_FORCED");
}

}  // namespace

int main() {
    testBootArgAndRequestValidation();
    testPeakLuminanceAndSliderMapping();
    testPolicyTablePrecedenceAndTelemetry();

    if (gFailures != 0) {
        std::fprintf(stderr, "dcn_hdr_refwhite_test: FAILED (%d/%d checks failed)\n", gFailures, gChecks);
        return 1;
    }
    std::printf("dcn_hdr_refwhite_test: PASS (%d/%d checks passed)\n", gChecks, gChecks);
    return 0;
}
