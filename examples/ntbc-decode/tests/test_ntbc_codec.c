#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "../../common/garnet_demo_common.h"
#include "../ntbc_codec_pure.h"

static void test_fp8_and_fp16_quantization(void) {
    // Verify OCP FP8 E4M3fn exact representable values, subnormals, saturation, and symmetry.
    const float exact_vals[] = { 0.0f, -0.0f, 0.5f, -0.5f, 1.0f, -1.0f, 1.75f, 14.0f, 448.0f, -448.0f };
    for (size_t i = 0u; i < sizeof(exact_vals) / sizeof(exact_vals[0]); ++i) {
        uint8_t q = ntbc_f32_to_fp8_e4m3(exact_vals[i]);
        float r = ntbc_fp8_e4m3_to_f32(q);
        assert(fabsf(r - exact_vals[i]) < 1e-6f);
    }
    assert(ntbc_fp8_e4m3_to_f32(ntbc_f32_to_fp8_e4m3(9999.0f)) == 448.0f);
    assert(ntbc_fp8_e4m3_to_f32(ntbc_f32_to_fp8_e4m3(-9999.0f)) == -448.0f);
    assert(isnan(ntbc_fp8_e4m3_to_f32(0x7fu)));

    // Subnormal accuracy check
    float sub = 3.0f / 512.0f;
    assert(fabsf(ntbc_fp8_e4m3_to_f32(ntbc_f32_to_fp8_e4m3(sub)) - sub) < 1e-6f);

    // FP16 round-trip across dynamic range
    for (int i = -100; i <= 100; ++i) {
        float x = (float)i * 0.03125f;
        float r = ntbc_f16_to_f32(ntbc_f32_to_f16(x));
        assert(fabsf(r - x) < 1e-3f);
    }
    printf("PASS: ntbc_fp8_e4m3_and_fp16_quantization\n");
}

static void test_analytical_bcn_projectors(void) {
    float rgb[16][3], rgb_dec[16][3];
    float rgba[16][4], rgba_dec[16][4];
    float ch0[16], ch1[16], ch0_dec[16], ch1_dec[16];
    for (int i = 0; i < 16; ++i) {
        float t = (float)i / 15.0f;
        rgb[i][0] = 0.15f + 0.70f * t;
        rgb[i][1] = 0.25f + 0.50f * t;
        rgb[i][2] = 0.80f - 0.60f * t;
        rgba[i][0] = rgb[i][0]; rgba[i][1] = rgb[i][1]; rgba[i][2] = rgb[i][2]; rgba[i][3] = 1.0f;
        ch0[i] = 0.10f + 0.85f * t;
        ch1[i] = 0.90f - 0.75f * t;
    }

    NTBCBlock8 b1 = ntbc_encode_bc1_block(rgb);
    ntbc_decode_bc1_block(b1, rgb_dec);
    GDemoQuality q1 = gdemo_quality_f32(&rgb[0][0], &rgb_dec[0][0], 48u);
    // Theoretical 4-level ramp limit over span 0.70 is ~25 dB; verify PCA matches anti-correlated B channel.
    assert(q1.psnr_db > 24.5);

    NTBCBlock8 b4 = ntbc_encode_bc4_block(ch0);
    ntbc_decode_bc4_block(b4, ch0_dec);
    GDemoQuality q4 = gdemo_quality_f32(ch0, ch0_dec, 16u);
    assert(q4.psnr_db > 29.0);

    NTBCBlock16 b5 = ntbc_encode_bc5_block(ch0, ch1);
    ntbc_decode_bc5_block(b5, ch0_dec, ch1_dec);
    GDemoQuality q5x = gdemo_quality_f32(ch0, ch0_dec, 16u);
    GDemoQuality q5y = gdemo_quality_f32(ch1, ch1_dec, 16u);
    assert(q5x.psnr_db > 29.0 && q5y.psnr_db > 29.0);

    NTBCBlock16 b7 = ntbc_encode_bc7_mode6(rgba);
    assert(ntbc_decode_bc7_mode6(b7, rgba_dec));
    GDemoQuality q7 = gdemo_quality_f32(&rgba[0][0], &rgba_dec[0][0], 64u);
    assert(q7.psnr_db > 38.0);

    printf("PASS: ntbc_analytical_bcn_projectors (BC1=%.1fdB BC4=%.1fdB BC5=%.1f/%.1fdB BC7-M6=%.1fdB)\n",
           q1.psnr_db, q4.psnr_db, q5x.psnr_db, q5y.psnr_db, q7.psnr_db);
}

static void test_ntbc_end_to_end_and_bitrate(void) {
    const uint32_t W = 128u, H = 128u;
    float *target = (float *)malloc((size_t)W * H * NTBC_PBR_CH * sizeof(float));
    float *decoded = (float *)malloc((size_t)W * H * NTBC_PBR_CH * sizeof(float));
    assert(target && decoded);
    ntbc_generate_pbr_material(W, H, target);

    NTBCAsset asset;
    assert(ntbc_asset_alloc(&asset, W, H));
    ntbc_train_material(&asset, target, 360u, 64u, 0.06f);

    double bpp_128 = ntbc_asset_bpp(&asset);
    // Check projected 4K bitrate (same pyramid ratios + fixed 12.5 KiB weights):
    NTBCAsset asset_4k_meta;
    memset(&asset_4k_meta, 0, sizeof(asset_4k_meta));
    asset_4k_meta.width = 4096u; asset_4k_meta.height = 4096u;
    for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
        asset_4k_meta.lw[l] = 4096u / kNtbcLevelDiv[l];
        asset_4k_meta.lh[l] = 4096u / kNtbcLevelDiv[l];
    }
    double bpp_4k = ntbc_asset_bpp(&asset_4k_meta);
    assert(bpp_4k < 8.0);

    uint32_t nblk = (W / 4u) * (H / 4u);
    NTBCBlock16 *bc7_alb = (NTBCBlock16 *)malloc(nblk * sizeof(NTBCBlock16));
    NTBCBlock16 *bc5_nrm = (NTBCBlock16 *)malloc(nblk * sizeof(NTBCBlock16));
    NTBCBlock16 *bc7_orm = (NTBCBlock16 *)malloc(nblk * sizeof(NTBCBlock16));
    assert(bc7_alb && bc5_nrm && bc7_orm);

    ntbc_decode_to_bcn_cpu(&asset, bc7_alb, bc5_nrm, bc7_orm, decoded);

    // Measure per-map PSNR (Albedo, Normal, ORM)
    float *ref_a = (float *)malloc((size_t)W * H * 3u * sizeof(float));
    float *dec_a = (float *)malloc((size_t)W * H * 3u * sizeof(float));
    float *ref_n = (float *)malloc((size_t)W * H * 3u * sizeof(float));
    float *dec_n = (float *)malloc((size_t)W * H * 3u * sizeof(float));
    float *ref_o = (float *)malloc((size_t)W * H * 3u * sizeof(float));
    float *dec_o = (float *)malloc((size_t)W * H * 3u * sizeof(float));
    for (size_t i = 0u; i < (size_t)W * H; ++i) {
        for (int c = 0; c < 3; ++c) {
            ref_a[3 * i + c] = target[i * NTBC_PBR_CH + c];
            dec_a[3 * i + c] = decoded[i * NTBC_PBR_CH + c];
            ref_n[3 * i + c] = target[i * NTBC_PBR_CH + 3 + c];
            dec_n[3 * i + c] = decoded[i * NTBC_PBR_CH + 3 + c];
            ref_o[3 * i + c] = target[i * NTBC_PBR_CH + 6 + c];
            dec_o[3 * i + c] = decoded[i * NTBC_PBR_CH + 6 + c];
        }
    }
    GDemoQuality qa = gdemo_quality_f32(ref_a, dec_a, (size_t)W * H * 3u);
    GDemoQuality qn = gdemo_quality_f32(ref_n, dec_n, (size_t)W * H * 3u);
    GDemoQuality qo = gdemo_quality_f32(ref_o, dec_o, (size_t)W * H * 3u);
    printf("INFO: ntbc_128 bpp=%.2f (4K=%.2f bpp vs 24 bpp BCn) PSNR Albedo=%.2fdB Normal=%.2fdB ORM=%.2fdB\n",
           bpp_128, bpp_4k, qa.psnr_db, qn.psnr_db, qo.psnr_db);
    assert(qa.psnr_db > 22.0 && qn.psnr_db > 24.0 && qo.psnr_db > 22.0);

    // Verify PPM round-trip loader integration
    const char *tmp = getenv("TMPDIR");
    char ppm_path[512];
    snprintf(ppm_path, sizeof(ppm_path), "%s/ntbc_test.ppm", tmp ? tmp : "/tmp");
    uint8_t *rgb8 = (uint8_t *)malloc((size_t)W * H * 3u);
    for (size_t i = 0u; i < (size_t)W * H * 3u; ++i) rgb8[i] = gdemo_f32_to_u8(ref_a[i]);
    assert(gdemo_write_ppm(ppm_path, W, H, rgb8));
    uint32_t rw = 0u, rh = 0u;
    uint8_t *loaded = gdemo_read_ppm(ppm_path, &rw, &rh);
    assert(loaded && rw == W && rh == H);
    ntbc_pbr_from_rgb8(rw, rh, loaded, decoded);
    assert(fabsf(decoded[0] - (float)loaded[0] / 255.0f) < 1e-5f);
    free(loaded);
    free(rgb8);
    remove(ppm_path);

    free(ref_a); free(dec_a); free(ref_n); free(dec_n); free(ref_o); free(dec_o);
    free(bc7_alb); free(bc5_nrm); free(bc7_orm);
    ntbc_asset_free(&asset);
    free(target);
    free(decoded);
    printf("PASS: ntbc_end_to_end_and_bitrate (4K=%.2f bpp < 8.0 bpp)\n", bpp_4k);
}

int main(void) {
    test_fp8_and_fp16_quantization();
    test_analytical_bcn_projectors();
    test_ntbc_end_to_end_and_bitrate();
    return 0;
}
