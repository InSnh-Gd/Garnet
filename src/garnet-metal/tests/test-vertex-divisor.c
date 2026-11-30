#include <stdint.h>
#include <stdio.h>
#include "garnet_vertex_divisor.h"

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fails++; \
        fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__); \
    } \
} while (0)

int main(void) {
    const garnet_vdiv_caps_t none = { .supported = 0u, .zero_divisor = 0u, .max_divisor = 1u };
    const garnet_vdiv_caps_t nonzero = { .supported = 1u, .zero_divisor = 0u, .max_divisor = 65535u };
    const garnet_vdiv_caps_t full = { .supported = 1u, .zero_divisor = 1u, .max_divisor = UINT32_MAX };

    uint32_t div = 99u;
    int need = 99;

    CHECK(garnet_vdiv_validate(GARNET_VSTEP_CONSTANT, 0u, &none, &div, &need) && div == 0u && need == 0,
          "constant step always succeeds without divisor extension");
    CHECK(garnet_vdiv_validate(GARNET_VSTEP_PER_VERTEX, 1u, &none, &div, &need) && div == 1u && need == 0,
          "per-vertex step always succeeds without divisor extension");
    CHECK(garnet_vdiv_validate(GARNET_VSTEP_PER_INSTANCE, 1u, &none, &div, &need) && div == 1u && need == 0,
          "per-instance stepRate=1 succeeds without divisor extension");
    CHECK(!garnet_vdiv_validate(GARNET_VSTEP_PER_INSTANCE, 2u, &none, &div, &need),
          "per-instance stepRate=2 rejected without extension");
    CHECK(!garnet_vdiv_validate(GARNET_VSTEP_PER_INSTANCE, 0u, &none, &div, &need),
          "per-instance stepRate=0 rejected without extension");
    CHECK(!garnet_vdiv_validate(GARNET_VSTEP_PER_INSTANCE, 2u, NULL, &div, &need),
          "per-instance stepRate=2 rejected with NULL caps");

    CHECK(garnet_vdiv_validate(GARNET_VSTEP_PER_INSTANCE, 2u, &nonzero, &div, &need) && div == 2u && need == 1,
          "per-instance stepRate=2 accepted with divisor extension");
    CHECK(garnet_vdiv_validate(GARNET_VSTEP_PER_INSTANCE, 65535u, &nonzero, &div, &need) && div == 65535u && need == 1,
          "per-instance max_divisor accepted");
    CHECK(!garnet_vdiv_validate(GARNET_VSTEP_PER_INSTANCE, 65536u, &nonzero, &div, &need),
          "per-instance max_divisor+1 rejected");
    CHECK(!garnet_vdiv_validate(GARNET_VSTEP_PER_INSTANCE, 0u, &nonzero, &div, &need),
          "per-instance stepRate=0 rejected when zero_divisor=0");

    CHECK(garnet_vdiv_validate(GARNET_VSTEP_PER_INSTANCE, 0u, &full, &div, &need) && div == 0u && need == 1,
          "per-instance stepRate=0 accepted when zero_divisor=1");
    CHECK(garnet_vdiv_validate(GARNET_VSTEP_PER_INSTANCE, (uint64_t)UINT32_MAX, &full, &div, &need) &&
          div == UINT32_MAX && need == 1,
          "per-instance UINT32_MAX accepted");
    CHECK(!garnet_vdiv_validate(GARNET_VSTEP_PER_INSTANCE, (uint64_t)UINT32_MAX + 1ull, &full, &div, &need),
          "per-instance >UINT32_MAX rejected without truncation");
    CHECK(!garnet_vdiv_validate(3u, 1u, &full, &div, &need),
          "patch/unknown step function rejected");

    printf("test-vertex-divisor: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
