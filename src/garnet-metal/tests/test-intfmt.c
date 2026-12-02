/*
 * test-intfmt.c - Clean-room C11 behavioral tests for gm_texture_format integer
 * render target clear saturation, boundary rounding/clamping, NaN handling, and
 * per-channel write-mask mapping.
 */
#include "core/gm_texture_format.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    VkClearColorValue cv;

    /* R8Uint (13): negative clamps to 0, >255 saturates to 255, NaN -> 0. */
    double u8_in[4] = { -5.0, 300.0, (double)NAN, 42.4 };
    assert(gm_intfmt_clear_value(13u, u8_in, &cv));
    assert(cv.uint32[0] == 0u);
    assert(cv.uint32[1] == 255u);
    assert(cv.uint32[2] == 0u);
    assert(cv.uint32[3] == 42u);

    /* R8Sint (14): clamps to [-128, 127]. */
    double s8_in[4] = { -999.0, 999.0, -17.0, 0.0 };
    assert(gm_intfmt_clear_value(14u, s8_in, &cv));
    assert(cv.int32[0] == -128);
    assert(cv.int32[1] == 127);
    assert(cv.int32[2] == -17);
    assert(cv.int32[3] == 0);

    /* RGBA16Uint (113) & RGBA16Sint (114). */
    double u16_in[4] = { -1.0, 70000.0, 65535.0, 1234.0 };
    assert(gm_intfmt_clear_value(113u, u16_in, &cv));
    assert(cv.uint32[0] == 0u && cv.uint32[1] == 65535u && cv.uint32[2] == 65535u && cv.uint32[3] == 1234u);

    double s16_in[4] = { -40000.0, 40000.0, -32768.0, 32767.0 };
    assert(gm_intfmt_clear_value(114u, s16_in, &cv));
    assert(cv.int32[0] == -32768 && cv.int32[1] == 32767 && cv.int32[2] == -32768 && cv.int32[3] == 32767);

    /* R32Uint (53) & R32Sint (54): UINT32_MAX / INT32_MIN / INT32_MAX boundaries. */
    double u32_in[4] = { -10.0, 5000000000.0, (double)UINT32_MAX, 7.0 };
    assert(gm_intfmt_clear_value(53u, u32_in, &cv));
    assert(cv.uint32[0] == 0u && cv.uint32[1] == UINT32_MAX && cv.uint32[2] == UINT32_MAX && cv.uint32[3] == 7u);

    double s32_in[4] = { -3000000000.0, 3000000000.0, (double)INT32_MIN, (double)INT32_MAX };
    assert(gm_intfmt_clear_value(54u, s32_in, &cv));
    assert(cv.int32[0] == INT32_MIN && cv.int32[1] == INT32_MAX);
    assert(cv.int32[2] == INT32_MIN && cv.int32[3] == INT32_MAX);

    /* Per-channel write-mask mapping (Metal: R=8, G=4, B=2, A=1 -> Vulkan: R=1, G=2, B=4, A=8). */
    assert(gm_intfmt_write_mask(0xFu, 4u) == 0xFu);
    assert(gm_intfmt_write_mask(0x8u, 1u) == 0x1u);
    assert(gm_intfmt_write_mask(0xFu, 1u) == 0x1u);
    assert(gm_intfmt_write_mask(0x0u, 4u) == 0x0u);

    printf("PASS test-intfmt\n");
    return 0;
}
