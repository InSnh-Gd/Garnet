#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "garnet_me_pure.h"
#include "garnet_gva_guard_pure.h"

static void test_me_codecs_and_formats(void) {
    assert(garnet_me_codec_supported(GARNET_ME_CODEC_AV1));
    assert(garnet_me_codec_supported(GARNET_ME_CODEC_VP9));
    assert(!garnet_me_codec_supported(GARNET_ME_FOURCC('a', 'v', 'c', '1')));
    assert(!garnet_me_codec_supported(GARNET_ME_FOURCC('h', 'v', 'c', '1')));
    assert(!garnet_me_codec_supported(0u));

    assert(garnet_me_dimensions_valid(1, 1));
    assert(garnet_me_dimensions_valid(1280, 720));
    assert(garnet_me_dimensions_valid(1920, 1080));
    assert(garnet_me_dimensions_valid(3840, 2160));
    assert(garnet_me_dimensions_valid(8192, 4352));
    /* Portrait surfaces (height > width and height > 256B-aligned pitch). */
    assert(garnet_me_dimensions_valid(1080, 1920));
    assert(garnet_me_dimensions_valid(2160, 3840));
    assert(garnet_me_dimensions_valid(256, 4096));
    assert(garnet_me_dimensions_valid(2400, 4352));
    assert(!garnet_me_dimensions_valid(0, 1080));
    assert(!garnet_me_dimensions_valid(1920, 0));
    assert(!garnet_me_dimensions_valid(-16, 1080));
    assert(!garnet_me_dimensions_valid(8193, 4352));
    assert(!garnet_me_dimensions_valid(8192, 4353));

    assert(garnet_me_pixel_format(8u, false) == GARNET_ME_PIXEL_NV12_VIDEO);
    assert(garnet_me_pixel_format(8u, true) == GARNET_ME_PIXEL_NV12_FULL);
    assert(garnet_me_pixel_format(10u, false) == GARNET_ME_PIXEL_P010_VIDEO);
    assert(garnet_me_pixel_format(10u, true) == GARNET_ME_PIXEL_P010_FULL);
    assert(garnet_me_pixel_format(12u, false) == GARNET_ME_PIXEL_P010_VIDEO);
    assert(garnet_me_pixel_format(12u, true) == GARNET_ME_PIXEL_P010_FULL);
    assert(garnet_me_pixel_format(9u, false) == 0u);
    assert(garnet_me_pixel_format(16u, false) == 0u);
    assert(garnet_me_pixel_format(0u, false) == 0u);
    assert(GARNET_ME_INFLIGHT_SLOTS == 3u);

    const struct garnet_me_format_key base = {
        .codec = GARNET_ME_CODEC_AV1, .width = 3840u, .height = 2160u, .bitDepth = 10u, .fullRange = false,
    };
    assert(garnet_me_can_accept_format(&base, &base));

    struct garnet_me_format_key diff = base;
    diff.codec = GARNET_ME_CODEC_VP9;
    assert(!garnet_me_can_accept_format(&base, &diff));

    diff = base;
    diff.width = 1920u;
    assert(!garnet_me_can_accept_format(&base, &diff));

    diff = base;
    diff.bitDepth = 8u;
    assert(!garnet_me_can_accept_format(&base, &diff));

    diff = base;
    diff.fullRange = true;
    assert(!garnet_me_can_accept_format(&base, &diff));
    assert(!garnet_me_can_accept_format(NULL, &base));
    assert(!garnet_me_can_accept_format(&base, NULL));
}

static void test_me_radv_path(void) {
    char out[256];
    const char *valid = "/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex/Contents/MacOS/GarnetVideoDec";
    const char *expected = "/Applications/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex/Contents/Resources/libvulkan_radeon.dylib";
    assert(garnet_me_radv_path(valid, out, sizeof(out)));
    assert(strcmp(out, expected) == 0);

    /* Exact-fit buffer vs 1-byte-short overflow guard. */
    const size_t exact = strlen(expected) + 1u;
    assert(garnet_me_radv_path(valid, out, exact));
    assert(!garnet_me_radv_path(valid, out, exact - 1u));

    /* Fail closed on relative paths, traversal, and wrong executable suffix. */
    assert(!garnet_me_radv_path("GarnetVideoDecoder.appex/Contents/MacOS/GarnetVideoDec", out, sizeof(out)));
    assert(!garnet_me_radv_path("/Applications/Garnet.app/../Evil.appex/Contents/MacOS/GarnetVideoDec", out, sizeof(out)));
    assert(!garnet_me_radv_path("/Applications/Garnet.app/Contents/MacOS/Garnet", out, sizeof(out)));
    assert(!garnet_me_radv_path("/Contents/MacOS/GarnetVideoDec", out, sizeof(out)));
    assert(!garnet_me_radv_path(NULL, out, sizeof(out)));
    assert(!garnet_me_radv_path(valid, NULL, sizeof(out)));
    assert(!garnet_me_radv_path(valid, out, 0u));
}

static void test_me_sandbox_gate(void) {
    const uint32_t okFlags = GM_GRNT_INFO_FLAG_VIDEO | GM_GRNT_INFO_FLAG_READY;

    /* Normal user-elected extension works even when passive S_vt_enable (GARNET_VT_INFO_FLAG_VT_ENABLED) is 0. */
    assert(garnet_me_gate_allows(501u, NULL, GM_KILL_ABSENT, ENOENT, true, 15u, okFlags, GARNET_VT_BUDGET_APP));
    /* AppSandbox EPERM/EACCES on /private/tmp/garnet-off defers cleanly to ABI 1.15 kernel flags. */
    assert(garnet_me_gate_allows(501u, "0", GM_KILL_UNREADABLE, EPERM, true, 15u, okFlags, GARNET_VT_BUDGET_APP));
    assert(garnet_me_gate_allows(501u, NULL, GM_KILL_UNREADABLE, EACCES, true, 16u, okFlags, GARNET_VT_BUDGET_APP));

    /* Every safety boundary must fail closed. */
    assert(!garnet_me_gate_allows(0u, NULL, GM_KILL_ABSENT, ENOENT, true, 15u, okFlags, GARNET_VT_BUDGET_APP));
    assert(!garnet_me_gate_allows(88u, NULL, GM_KILL_ABSENT, ENOENT, true, 15u, okFlags, GARNET_VT_BUDGET_APP));
    assert(!garnet_me_gate_allows(501u, "1", GM_KILL_ABSENT, ENOENT, true, 15u, okFlags, GARNET_VT_BUDGET_APP));
    assert(!garnet_me_gate_allows(501u, NULL, GM_KILL_PRESENT, 0, true, 15u, okFlags, GARNET_VT_BUDGET_APP));
    assert(!garnet_me_gate_allows(501u, NULL, GM_KILL_UNREADABLE, EIO, true, 15u, okFlags, GARNET_VT_BUDGET_APP));
    assert(!garnet_me_gate_allows(501u, NULL, GM_KILL_ABSENT, ENOENT, false, 15u, okFlags, GARNET_VT_BUDGET_APP));
    assert(!garnet_me_gate_allows(501u, NULL, GM_KILL_ABSENT, ENOENT, true, 14u, okFlags, GARNET_VT_BUDGET_APP));
    assert(!garnet_me_gate_allows(501u, NULL, GM_KILL_ABSENT, ENOENT, true, 15u, GM_GRNT_INFO_FLAG_READY, GARNET_VT_BUDGET_APP));
    assert(!garnet_me_gate_allows(501u, NULL, GM_KILL_ABSENT, ENOENT, true, 15u, okFlags | GM_GRNT_INFO_FLAG_HUNG, GARNET_VT_BUDGET_APP));
    assert(!garnet_me_gate_allows(501u, NULL, GM_KILL_ABSENT, ENOENT, true, 15u, okFlags | GARNET_VT_INFO_FLAG_KILL_SWITCH, GARNET_VT_BUDGET_APP));
    assert(!garnet_me_gate_allows(501u, NULL, GM_KILL_ABSENT, ENOENT, true, 15u, okFlags | GARNET_VT_INFO_FLAG_VT_DENIED, GARNET_VT_BUDGET_APP));
    assert(!garnet_me_gate_allows(501u, NULL, GM_KILL_ABSENT, ENOENT, true, 15u, okFlags, 0u));
}

static void test_me_frame_outcomes(void) {
    /* Normal visible frame. */
    struct garnet_me_frame_outcome o = garnet_me_decide_frame_outcome(0, 0, true, false, false);
    assert(o.emitBuffer && !o.dropped && o.meError == GARNET_ME_OK);

    /* AV1/VP9 alt-ref hidden TU (no displayable frame) -> dropped cleanly without error. */
    o = garnet_me_decide_frame_outcome(0, 0, false, false, false);
    assert(!o.emitBuffer && o.dropped && o.meError == GARNET_ME_OK);

    /* Seek / reference-only frame requested with options.doNotOutputFrame. */
    o = garnet_me_decide_frame_outcome(0, 0, true, true, false);
    assert(!o.emitBuffer && o.dropped && o.meError == GARNET_ME_OK);

    /* Malformed bitstream -> MEErrorParsingFailure (session remains healthy). */
    assert(GARNET_ME_VK_ERR_INVALID_STD_KHR == -1000299000);
    o = garnet_me_decide_frame_outcome(GARNET_ME_VK_ERR_INVALID_STD_KHR, 0, true, false, false);
    assert(!o.emitBuffer && !o.dropped && o.meError == GARNET_ME_ERR_PARSING);

    o = garnet_me_decide_frame_outcome(GARNET_ME_VK_INCOMPLETE, 0, true, false, false);
    assert(!o.emitBuffer && !o.dropped && o.meError == GARNET_ME_ERR_PARSING);

    /* Allocation failure -> MEErrorAllocationFailure. */
    o = garnet_me_decide_frame_outcome(GARNET_ME_VK_ERR_DEVICE_OOM, 0, true, false, false);
    assert(!o.emitBuffer && !o.dropped && o.meError == GARNET_ME_ERR_ALLOCATION);

    /* Unsupported format/layout/profile -> MEErrorUnsupportedFeature. */
    o = garnet_me_decide_frame_outcome(GARNET_ME_VK_ERR_FORMAT, 0, true, false, false);
    assert(!o.emitBuffer && !o.dropped && o.meError == GARNET_ME_ERR_UNSUPPORTED);
    assert(GARNET_ME_VK_ERR_LAYOUT_KHR == -1000023001);
    o = garnet_me_decide_frame_outcome(GARNET_ME_VK_ERR_LAYOUT_KHR, 0, true, false, false);
    assert(!o.emitBuffer && !o.dropped && o.meError == GARNET_ME_ERR_UNSUPPORTED);
    assert(GARNET_ME_VK_ERR_PROFILE_FMT_KHR == -1000023003);
    o = garnet_me_decide_frame_outcome(GARNET_ME_VK_ERR_PROFILE_FMT_KHR, 0, true, false, false);
    assert(!o.emitBuffer && !o.dropped && o.meError == GARNET_ME_ERR_UNSUPPORTED);

    /* Dynamic resolution output extent resolution & bounds */
    uint32_t outW = 0, outH = 0;
    assert(garnet_me_resolve_output_extent(1920u, 1080u, 1920u, 1080u, &outW, &outH) &&
           outW == 1920u && outH == 1080u);
    assert(garnet_me_resolve_output_extent(640u, 360u, 1280u, 720u, &outW, &outH) &&
           outW == 640u && outH == 360u);
    assert(garnet_me_resolve_output_extent(0u, 0u, 1280u, 720u, &outW, &outH) &&
           outW == 1280u && outH == 720u);
    assert(garnet_me_resolve_output_extent(8192u, 4352u, 8192u, 4352u, &outW, &outH) &&
           outW == 8192u && outH == 4352u);
    /* Oversized or > coded extent fails closed */
    assert(!garnet_me_resolve_output_extent(1920u, 1080u, 1280u, 720u, &outW, &outH));
    assert(!garnet_me_resolve_output_extent(8193u, 4352u, 8193u, 4352u, &outW, &outH));
    assert(!garnet_me_resolve_output_extent(8192u, 4353u, 8192u, 4353u, &outW, &outH));
    assert(!garnet_me_resolve_output_extent(0u, 0u, 0u, 720u, &outW, &outH));
    assert(!garnet_me_resolve_output_extent(640u, 360u, 1280u, 720u, NULL, &outH));
    assert(!garnet_me_resolve_output_extent(640u, 360u, 1280u, 720u, &outW, NULL));

    /* GPU retire timeout / poisoned session -> MEErrorInternalFailure and never emit buffer. */
    o = garnet_me_decide_frame_outcome(0, -4 /* VK_ERROR_DEVICE_LOST */, true, false, true);
    assert(!o.emitBuffer && !o.dropped && o.meError == GARNET_ME_ERR_INTERNAL);

    /* Stream frame-duration telemetry threshold (1/fps, not hardcoded 16.7ms). */
    const uint64_t budget24 = garnet_me_frame_budget_ns(1001, 24000);
    assert(budget24 >= 41700000ull && budget24 <= 41720000ull);
    assert(!garnet_me_is_slow_frame(25000000ull, budget24));
    assert(garnet_me_is_slow_frame(45000000ull, budget24));
    const uint64_t budget120 = garnet_me_frame_budget_ns(1, 120);
    assert(budget120 >= 8330000ull && budget120 <= 8340000ull);
    assert(!garnet_me_is_slow_frame(7000000ull, budget120));
    assert(garnet_me_is_slow_frame(10000000ull, budget120));
    assert(garnet_me_frame_budget_ns(0, 0) == 16666667ull);
}

static void test_gva_version_and_abi_guard(void) {
    struct garnet_gva_os_version v = garnet_gva_parse_os_version("26.7.2");
    assert(v.valid && v.major == 26u && v.minor == 7u && v.patch == 2u);
    assert(garnet_gva_os_version_ok(v, 7u));
    /* OS upgrade beyond verified minor or major fails closed (downgrade/drift guard). */
    assert(!garnet_gva_os_version_ok(v, 6u));
    assert(!garnet_gva_os_version_ok(garnet_gva_parse_os_version("27.0.0"), 99u));
    assert(!garnet_gva_os_version_ok(garnet_gva_parse_os_version("15.5"), 99u));
    assert(!garnet_gva_os_version_ok(garnet_gva_parse_os_version("26.7.2-beta"), 99u));
    assert(!garnet_gva_os_version_ok(garnet_gva_parse_os_version(""), 99u));
    assert(!garnet_gva_os_version_ok(garnet_gva_parse_os_version(NULL), 99u));

    struct garnet_gva_probe_state st = {
        .os = v,
        .abiMinor = 15u,
        .infoFlags = GM_GRNT_INFO_FLAG_VIDEO | GM_GRNT_INFO_FLAG_READY,
        .budgetFlags = GARNET_VT_BUDGET_APP,
        .resolvedSymbols = GARNET_GVA_SYM_REQUIRED_DECODE,
        .expectedStructBytes = 128u,
        .observedStructBytes = 128u,
        .bundleVerified = true,
        .gvaOptIn = true,
        .vtDisabled = false,
    };
    assert(garnet_gva_abi_ready(&st, 7u));

    /* Fail closed on any missing symbol, struct-size drift, kill-switch, hang, or unverified bundle. */
    struct garnet_gva_probe_state bad = st;
    bad.resolvedSymbols &= ~GARNET_GVA_SYM_SURFACE_BIND;
    assert(!garnet_gva_abi_ready(&bad, 7u));

    bad = st;
    bad.observedStructBytes = 136u;
    assert(!garnet_gva_abi_ready(&bad, 7u));

    bad = st;
    bad.bundleVerified = false;
    assert(!garnet_gva_abi_ready(&bad, 7u));

    bad = st;
    bad.gvaOptIn = false;
    assert(!garnet_gva_abi_ready(&bad, 7u));

    bad = st;
    bad.vtDisabled = true;
    assert(!garnet_gva_abi_ready(&bad, 7u));

    bad = st;
    bad.infoFlags |= GARNET_VT_INFO_FLAG_KILL_SWITCH;
    assert(!garnet_gva_abi_ready(&bad, 7u));

    bad = st;
    bad.abiMinor = 14u;
    assert(!garnet_gva_abi_ready(&bad, 7u));
}

static void test_gva_registry_boundary(void) {
    /* Never advertise IOGVA* keys unless VCN, garnet-gva=1 boot-arg, AND bundle ABI probe are all green. */
    struct garnet_gva_registry_plan p = garnet_gva_registry_policy(
        false, true, true, GARNET_GVA_CODEC_H264 | GARNET_GVA_CODEC_HEVC, false);
    assert(!p.publishRendererId && !p.publishCodecTable && !p.publishXDecode && p.codecMask == 0u);

    p = garnet_gva_registry_policy(true, false, true, GARNET_GVA_CODEC_H264 | GARNET_GVA_CODEC_HEVC, false);
    assert(!p.publishRendererId && !p.publishCodecTable && p.codecMask == 0u);

    p = garnet_gva_registry_policy(true, true, false, GARNET_GVA_CODEC_H264 | GARNET_GVA_CODEC_HEVC, false);
    assert(!p.publishRendererId && !p.publishCodecTable && p.codecMask == 0u);

    /* Verified H.264 + HEVC keeps IOGVAXDecode (VP9) OFF by default and strips unknown/AV1 bits. */
    p = garnet_gva_registry_policy(
        true, true, true, GARNET_GVA_CODEC_H264 | GARNET_GVA_CODEC_HEVC | GARNET_GVA_CODEC_VP9 | 0x80u, false);
    assert(p.publishRendererId && p.publishCodecTable && !p.publishXDecode);
    assert(p.codecMask == (GARNET_GVA_CODEC_H264 | GARNET_GVA_CODEC_HEVC));

    /* Explicit opt-in for VP9 XDecode requires base H.264/HEVC plus explicit flag. */
    p = garnet_gva_registry_policy(
        true, true, true, GARNET_GVA_CODEC_H264 | GARNET_GVA_CODEC_HEVC | GARNET_GVA_CODEC_VP9, true);
    assert(p.publishRendererId && p.publishCodecTable && p.publishXDecode);
    assert(p.codecMask == (GARNET_GVA_CODEC_H264 | GARNET_GVA_CODEC_HEVC | GARNET_GVA_CODEC_VP9));

    /* VP9-only request without H.264/HEVC stays off (MediaExtension owns standalone VP9/AV1). */
    p = garnet_gva_registry_policy(true, true, true, GARNET_GVA_CODEC_VP9, true);
    assert(!p.publishRendererId && !p.publishCodecTable && !p.publishXDecode && p.codecMask == 0u);
}

static void test_me_abi_v2_and_native_vcn5_policy(void) {
    /* ABI v2.0 resets minor to 0; both garnet_me_abi_version_ok and garnet_gva_abi_ready must accept 2.0
     * while still failing closed on 1.14. */
    assert(garnet_me_abi_version_ok(2u, 0u));
    assert(garnet_me_abi_version_ok(2u, 1u));
    assert(garnet_me_abi_version_ok(1u, 15u));
    assert(!garnet_me_abi_version_ok(1u, 14u));
    assert(!garnet_me_abi_version_ok(0u, 14u));

    const uint32_t effV2 = garnet_vt_effective_abi_minor(2u, 0u);
    assert(effV2 >= 200u);
    const uint32_t okFlags = GM_GRNT_INFO_FLAG_VIDEO | GM_GRNT_INFO_FLAG_READY;
    assert(garnet_me_gate_allows(501u, NULL, GM_KILL_ABSENT, ENOENT, true, effV2, okFlags, GARNET_VT_BUDGET_APP));

    struct garnet_gva_probe_state st = {
        .os = garnet_gva_parse_os_version("26.7.2"),
        .abiMajor = 2u,
        .abiMinor = 0u,
        .infoFlags = okFlags,
        .budgetFlags = GARNET_VT_BUDGET_APP,
        .resolvedSymbols = GARNET_GVA_SYM_REQUIRED_DECODE,
        .expectedStructBytes = 128u,
        .observedStructBytes = 128u,
        .bundleVerified = true,
        .gvaOptIn = true,
        .vtDisabled = false,
    };
    assert(garnet_gva_abi_ready(&st, 7u));
    st.abiMajor = 1u;
    st.abiMinor = 14u;
    assert(!garnet_gva_abi_ready(&st, 7u));

    const uint32_t fullInfo = RDNA4N_CAP_VCN_UNIFIED | RDNA4N_CAP_VCN5_MULTI_SUBMIT;
    const uint32_t fullVideo = RDNA4N_VIDEO_DECODE | RDNA4N_VIDEO_MULTI_SUBMIT;
    /* AV1 8-bit and 10-bit non-film-grain route to Native VCN 5.0 when enabled and caps present. */
    assert(garnet_me_should_try_native_vcn5(GARNET_ME_CODEC_AV1, 8u, false, true, fullInfo, fullVideo, 0u));
    assert(garnet_me_should_try_native_vcn5(GARNET_ME_CODEC_AV1, 10u, false, true, fullInfo, fullVideo, 0u));
    /* Kill-switch GARNET_VCN_NATIVE=0 disables native immediately -> Vulkan Video fallback. */
    assert(!garnet_me_should_try_native_vcn5(GARNET_ME_CODEC_AV1, 8u, false, false, fullInfo, fullVideo, 0u));
    /* VP9 routes to Vulkan Video fallback. */
    assert(!garnet_me_should_try_native_vcn5(GARNET_ME_CODEC_VP9, 8u, false, true, fullInfo, fullVideo, 0u));
    /* Edge profiles (12-bit, film grain) route to Vulkan Video fallback. */
    assert(!garnet_me_should_try_native_vcn5(GARNET_ME_CODEC_AV1, 12u, false, true, fullInfo, fullVideo, 0u));
    assert(!garnet_me_should_try_native_vcn5(GARNET_ME_CODEC_AV1, 8u, true, true, fullInfo, fullVideo, 0u));
    /* Missing ABI v2.0 multi-submit caps or disabled AV1 fuse -> Vulkan Video fallback. */
    assert(!garnet_me_should_try_native_vcn5(GARNET_ME_CODEC_AV1, 8u, false, true, RDNA4N_CAP_VCN_UNIFIED, fullVideo, 0u));
    assert(!garnet_me_should_try_native_vcn5(GARNET_ME_CODEC_AV1, 8u, false, true, fullInfo, RDNA4N_VIDEO_DECODE, 0u));
    assert(!garnet_me_should_try_native_vcn5(GARNET_ME_CODEC_AV1, 8u, false, true, fullInfo, fullVideo, RDNA4N_VIDEO_DISABLE_AV1));
}

int main(void) {
    test_me_codecs_and_formats();
    test_me_radv_path();
    test_me_sandbox_gate();
    test_me_frame_outcomes();
    test_gva_version_and_abi_guard();
    test_gva_registry_boundary();
    test_me_abi_v2_and_native_vcn5_policy();
    puts("PASS: test-media-ext (all 7 suites)");
    return 0;
}
