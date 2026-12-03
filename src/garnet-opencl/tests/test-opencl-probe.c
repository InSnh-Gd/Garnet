#define _POSIX_C_SOURCE 200809L
#include "garnet_cl_probe_pure.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int find_candidate(char candidates[][GARNET_CL_PROBE_PATH_MAX], size_t count, const char *target) {
    for (size_t i = 0u; i < count; ++i) {
        if (strcmp(candidates[i], target) == 0) return (int)i;
    }
    return -1;
}

static void test_icd_candidate_priority(void) {
    /* Create a temporary Vulkan ICD JSON manifest to test VK_ICD_FILENAMES extraction. */
    char json_path[] = "/tmp/garnet_cl_icd_XXXXXX";
    const int fd = mkstemp(json_path);
    assert(fd >= 0);
    const char *manifest =
        "{\n"
        "  \"file_format_version\": \"1.0.0\",\n"
        "  \"ICD\": {\n"
        "    \"library_path\": \"./custom/libvulkan_radeon.dylib\",\n"
        "    \"api_version\": \"1.4.0\"\n"
        "  }\n"
        "}\n";
    assert(write(fd, manifest, strlen(manifest)) == (ssize_t)strlen(manifest));
    close(fd);

    char out[GARNET_CL_PROBE_MAX_CANDIDATES][GARNET_CL_PROBE_PATH_MAX];

    /* 1. Explicit GARNET_OPENCL_VK_ICD takes sole fail-closed priority. */
    size_t n = garnet_cl_vk_collect_icd_candidates(
        true, "/override/icd.dylib", "/garnet/icd.dylib", json_path, "/dyld/dir",
        out, GARNET_CL_PROBE_MAX_CANDIDATES);
    assert(n == 1u);
    assert(strcmp(out[0], "/override/icd.dylib") == 0);

    /* 2. macOS search order: GARNET_VK_ICD, VK_ICD_FILENAMES, DYLD_LIBRARY_PATH,
     *    GarnetMetal.bundle, Application Support, bare dylib, THEN /usr/local fallback. */
    n = garnet_cl_vk_collect_icd_candidates(
        true, NULL, "/env/garnet_vk.dylib", json_path, "/opt/custom/lib:/second/lib",
        out, GARNET_CL_PROBE_MAX_CANDIDATES);
    const int idx_garnet_env = find_candidate(out, n, "/env/garnet_vk.dylib");
    const int idx_vk_icd     = find_candidate(out, n, "/tmp/custom/libvulkan_radeon.dylib");
    const int idx_dyld0      = find_candidate(out, n, "/opt/custom/lib/libvulkan_radeon.dylib");
    const int idx_dyld1      = find_candidate(out, n, "/second/lib/libvulkan_radeon.dylib");
    const int idx_bundle     = find_candidate(out, n, "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib");
    const int idx_support    = find_candidate(out, n, "/Library/Application Support/Garnet/libvulkan_radeon.dylib");
    const int idx_usr_local  = find_candidate(out, n, "/usr/local/lib/libvulkan_radeon.dylib");

    assert(idx_garnet_env == 0);
    assert(idx_vk_icd > idx_garnet_env);
    assert(idx_dyld0 > idx_vk_icd);
    assert(idx_dyld1 > idx_dyld0);
    assert(idx_bundle > idx_dyld1);
    assert(idx_support > idx_bundle);
    assert(idx_usr_local > idx_bundle);
    assert(idx_usr_local > idx_support);

    /* 3. Linux search order keeps native .so defaults and honors VK_ICD_FILENAMES. */
    n = garnet_cl_vk_collect_icd_candidates(
        false, NULL, NULL, "/opt/mesa/libvulkan_radeon.so", NULL,
        out, GARNET_CL_PROBE_MAX_CANDIDATES);
    assert(find_candidate(out, n, "/opt/mesa/libvulkan_radeon.so") == 0);
    assert(find_candidate(out, n, "libvulkan_radeon.so") > 0);
    assert(find_candidate(out, n, "libvulkan.so.1") > 0);

    unlink(json_path);
    printf("[PASS] test_icd_candidate_priority\n");
}

static void test_clspv_candidate_priority(void) {
    char out[GARNET_CL_PROBE_MAX_CANDIDATES][GARNET_CL_PROBE_PATH_MAX];

    /* 1. Explicit GARNET_CLSPV takes sole fail-closed priority when GARNET_OPENCL_CLSPV is unset. */
    size_t n = garnet_cl_collect_clspv_candidates(
        NULL, "/custom/bin/clspv", "/usr/bin:/opt/tools/bin",
        out, GARNET_CL_PROBE_MAX_CANDIDATES);
    assert(n == 1u);
    assert(strcmp(out[0], "/custom/bin/clspv") == 0);

    /* 2. Garnet support dirs and PATH entries precede /usr/local/bin/clspv. */
    n = garnet_cl_collect_clspv_candidates(
        NULL, NULL, "/nix/profile/bin:/custom/tools",
        out, GARNET_CL_PROBE_MAX_CANDIDATES);
    const int idx_bundle    = find_candidate(out, n, "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/clspv");
    const int idx_support   = find_candidate(out, n, "/Library/Application Support/Garnet/bin/clspv");
    const int idx_path0     = find_candidate(out, n, "/nix/profile/bin/clspv");
    const int idx_path1     = find_candidate(out, n, "/custom/tools/clspv");
    const int idx_usr_local = find_candidate(out, n, "/usr/local/bin/clspv");

    assert(idx_bundle >= 0);
    assert(idx_support > idx_bundle);
    assert(idx_path0 > idx_support);
    assert(idx_path1 > idx_path0);
    assert(idx_usr_local > idx_path1);

    printf("[PASS] test_clspv_candidate_priority\n");
}

static void test_max_clock_derivation(void) {
    /* 1. Linux sysfs pp_dpm_sclk parsing selects highest advertised MHz. */
    assert(garnet_cl_parse_dpm_sclk_mhz("0: 500Mhz \n1: 2100Mhz \n2: 3130Mhz *\n") == 3130u);
    assert(garnet_cl_parse_dpm_sclk_mhz("0: 800Mhz *\n1: 2450Mhz\n") == 2450u);
    assert(garnet_cl_parse_dpm_sclk_mhz("invalid text") == 0u);
    assert(garnet_cl_parse_dpm_sclk_mhz(NULL) == 0u);

    /* 2. Explicit env override takes precedence when valid, ignored when bogus. */
    assert(garnet_cl_derive_max_clock_mhz("2970", 2400u, 0.5f) == 2970u);
    assert(garnet_cl_derive_max_clock_mhz("0", 2400u, 0.5f) == 2400u);
    assert(garnet_cl_derive_max_clock_mhz("bad", 2400u, 0.5f) == 2400u);

    /* 3. Platform telemetry clock overrides timestampPeriod fallback. */
    assert(garnet_cl_derive_max_clock_mhz(NULL, 2850u, 10.0f) == 2850u);

    /* 4. Core-clock timestampPeriod (< 2.0 ns, > 500 MHz) derives real MHz. */
    assert(garnet_cl_derive_max_clock_mhz(NULL, 0u, 0.4f) == 2500u);
    assert(garnet_cl_derive_max_clock_mhz(NULL, 0u, 0.3125f) == 3200u);

    /* 5. Refclk timestampPeriod (>= 2.0 ns, e.g. 10 ns = 100 MHz crystal) falls back to non-zero 1000 MHz per OpenCL 3.0. */
    assert(garnet_cl_derive_max_clock_mhz(NULL, 0u, 10.0f) == GARNET_CL_FALLBACK_MAX_CLOCK_MHZ);
    assert(garnet_cl_derive_max_clock_mhz(NULL, 0u, 0.0f) == GARNET_CL_FALLBACK_MAX_CLOCK_MHZ);
    assert(GARNET_CL_FALLBACK_MAX_CLOCK_MHZ == 1000u);

    printf("[PASS] test_max_clock_derivation\n");
}

int main(void) {
    test_icd_candidate_priority();
    test_clspv_candidate_priority();
    test_max_clock_derivation();
    printf("ALL OPENCL PROBE TESTS PASSED\n");
    return 0;
}
