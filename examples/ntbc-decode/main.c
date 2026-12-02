#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../common/garnet_demo_common.h"
#include "ntbc_codec_pure.h"
#include "ntbc_vulkan.h"

#ifdef __APPLE__
extern bool ntbc_metal4_decode(const NTBCAsset *a, const char *msl_path, uint32_t iters,
                               double *out_full_ms, double *out_tile256_ms,
                               char *out_dev_name, size_t dev_cap);
extern bool ntbc_macos_show_window(uint32_t w, uint32_t h, const float *ref_9ch, const float *dec_9ch);
#endif

static void write_split_ppm(const char *path, uint32_t w, uint32_t h,
                            const float *ref_9ch, const float *dec_9ch) {
    uint8_t *rgb = (uint8_t *)malloc((size_t)w * h * 3u);
    if (!rgb) return;
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            size_t idx = (size_t)y * w + x;
            const float *src = (x < w / 2u) ? &ref_9ch[idx * NTBC_PBR_CH] : &dec_9ch[idx * NTBC_PBR_CH];
            if (x == w / 2u) {
                rgb[3 * idx + 0] = 255; rgb[3 * idx + 1] = 215; rgb[3 * idx + 2] = 50;
            } else {
                rgb[3 * idx + 0] = gdemo_f32_to_u8(src[0]);
                rgb[3 * idx + 1] = gdemo_f32_to_u8(src[1]);
                rgb[3 * idx + 2] = gdemo_f32_to_u8(src[2]);
            }
        }
    }
    gdemo_write_ppm(path, w, h, rgb);
    free(rgb);
}

int main(int argc, char **argv) {
    bool window = gdemo_arg_has(argc, argv, "--window");
    const char *tex_path = gdemo_arg_str(argc, argv, "--texture", NULL);
    const char *dump_ppm = gdemo_arg_str(argc, argv, "--dump-ppm", NULL);
    const char *shader_dir = gdemo_arg_str(argc, argv, "--shader-dir", "examples/ntbc-decode/shaders");
    const char *api = gdemo_arg_str(argc, argv, "--api", "both");
    uint32_t res = gdemo_arg_u32(argc, argv, "--res", 256u);
    uint32_t train_steps = gdemo_arg_u32(argc, argv, "--steps", 360u);
    uint32_t iters = gdemo_arg_u32(argc, argv, "--iters", 8u);

    uint32_t w = res, h = res;
    float *target_9ch = NULL;
    if (tex_path) {
        uint8_t *rgb = gdemo_read_ppm(tex_path, &w, &h);
        if (!rgb) {
            fprintf(stderr, "ntbc-decode: failed to load PPM %s\n", tex_path);
            return 1;
        }
        w &= ~3u; h &= ~3u;
        if (w < 16u || h < 16u) { free(rgb); return 1; }
        target_9ch = (float *)malloc((size_t)w * h * NTBC_PBR_CH * sizeof(float));
        if (!target_9ch) { free(rgb); return 1; }
        ntbc_pbr_from_rgb8(w, h, rgb, target_9ch);
        free(rgb);
    } else {
        w = (w < 16u) ? 16u : (w & ~3u);
        h = (h < 16u) ? 16u : (h & ~3u);
        target_9ch = (float *)malloc((size_t)w * h * NTBC_PBR_CH * sizeof(float));
        if (!target_9ch) return 1;
        ntbc_generate_pbr_material(w, h, target_9ch);
    }

    NTBCAsset asset;
    if (!ntbc_asset_alloc(&asset, w, h)) { free(target_9ch); return 1; }

    double t_tr0 = gdemo_now_ms();
    ntbc_train_material(&asset, target_9ch, train_steps, 64u, 0.06f);
    double train_ms = gdemo_now_ms() - t_tr0;

    uint32_t nblk = (w / 4u) * (h / 4u);
    NTBCBlock16 *bc7_alb = (NTBCBlock16 *)malloc(nblk * sizeof(NTBCBlock16));
    NTBCBlock16 *bc5_nrm = (NTBCBlock16 *)malloc(nblk * sizeof(NTBCBlock16));
    NTBCBlock16 *bc7_orm = (NTBCBlock16 *)malloc(nblk * sizeof(NTBCBlock16));
    float *decoded_9ch = (float *)malloc((size_t)w * h * NTBC_PBR_CH * sizeof(float));
    if (!bc7_alb || !bc5_nrm || !bc7_orm || !decoded_9ch) {
        free(bc7_alb); free(bc5_nrm); free(bc7_orm); free(decoded_9ch);
        ntbc_asset_free(&asset); free(target_9ch); return 1;
    }

    // Compute exact 4K bitrate projection using the same 4-level FP8 pyramid + 12.5 KiB MLP weights.
    NTBCAsset meta_4k = {0};
    meta_4k.width = 4096u; meta_4k.height = 4096u;
    for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
        meta_4k.lw[l] = 4096u / kNtbcLevelDiv[l];
        meta_4k.lh[l] = 4096u / kNtbcLevelDiv[l];
    }
    double bpp_4k = ntbc_asset_bpp(&meta_4k);
    double ntbc_4k_mib = (double)ntbc_asset_payload_bytes(&meta_4k) / (1024.0 * 1024.0);
    double bcn_4k_mib = (4096.0 * 4096.0 * 3.0) / (1024.0 * 1024.0); // BC7 + BC5 + BC7 = 24 bpp

    printf("=== Garnet RDNA 5-Style NTBC Decode-to-BCn Demo ===\n");
    printf("Material     : %s (%ux%u, 9-ch PBR, train=%u steps in %.1f ms)\n",
           tex_path ? tex_path : "procedural 9-ch PBR", w, h, train_steps, train_ms);
    printf("4K Footprint : %.2f MiB (%.2f bpp) vs %.2f MiB (24.00 bpp BC7+BC5+BC7) -> %.2fx smaller\n",
           ntbc_4k_mib, bpp_4k, bcn_4k_mib, bcn_4k_mib / ntbc_4k_mib);

    bool want_vk = strcmp(api, "vulkan") == 0 || strcmp(api, "both") == 0;
    bool want_mtl = strcmp(api, "metal") == 0 || strcmp(api, "both") == 0;
    bool ran_vk = false;

    if (want_vk) {
        NTBCRunMetrics vk_m;
        if (ntbc_vulkan_decode(&asset, shader_dir, iters, bc7_alb, bc5_nrm, bc7_orm, &vk_m)) {
            double scale_4k = (4096.0 * 4096.0) / ((double)w * h);
            printf("Vulkan 1.4   : %s WMMA [%s] | decode=%.3f ms (proj 4K=%.2f ms, 256^2 tile=%.3f ms)\n",
                   vk_m.used_fp8 ? "FP8 E4M3" : "FP16", vk_m.device_name,
                   vk_m.decode_full_ms, vk_m.decode_full_ms * scale_4k, vk_m.decode_tile256_ms);
            ran_vk = true;
        }
    }

#ifdef __APPLE__
    if (want_mtl) {
        char msl_path[512];
        snprintf(msl_path, sizeof(msl_path), "%s/ntbc_decode.metal", shader_dir);
        double mtl_full = 0.0, mtl_tile = 0.0;
        char mtl_dev[128] = {0};
        if (ntbc_metal4_decode(&asset, msl_path, iters, &mtl_full, &mtl_tile, mtl_dev, sizeof(mtl_dev))) {
            double scale_4k = (4096.0 * 4096.0) / ((double)w * h);
            printf("Metal 4      : matmul2d [%s] | decode=%.3f ms (proj 4K=%.2f ms, 256^2 tile=%.3f ms)\n",
                   mtl_dev, mtl_full, mtl_full * scale_4k, mtl_tile);
        }
    }
#else
    (void)want_mtl;
#endif

    // Decode BCn blocks into reconstructed 9-channel PBR for exact PSNR/MSE report.
    double t_cpu0 = gdemo_now_ms();
    if (!ran_vk) {
        ntbc_decode_to_bcn_cpu(&asset, bc7_alb, bc5_nrm, bc7_orm, decoded_9ch);
    } else {
        uint32_t bx_cnt = w / 4u, by_cnt = h / 4u;
        for (uint32_t by = 0u; by < by_cnt; ++by) {
            for (uint32_t bx = 0u; bx < bx_cnt; ++bx) {
                size_t bi = (size_t)by * bx_cnt + bx;
                float d_alb[16][4], d_orm[16][4], d_nx[16], d_ny[16];
                ntbc_decode_bc7_mode6(bc7_alb[bi], d_alb);
                ntbc_decode_bc5_block(bc5_nrm[bi], d_nx, d_ny);
                ntbc_decode_bc7_mode6(bc7_orm[bi], d_orm);
                for (uint32_t ty = 0u; ty < 4u; ++ty) {
                    for (uint32_t tx = 0u; tx < 4u; ++tx) {
                        uint32_t k = ty * 4u + tx;
                        float *dst = &decoded_9ch[((size_t)(by * 4u + ty) * w + (bx * 4u + tx)) * NTBC_PBR_CH];
                        float snx = d_nx[k] * 2.0f - 1.0f, sny = d_ny[k] * 2.0f - 1.0f;
                        float snz = sqrtf(fmaxf(0.0f, 1.0f - snx * snx - sny * sny));
                        dst[0] = d_alb[k][0]; dst[1] = d_alb[k][1]; dst[2] = d_alb[k][2];
                        dst[3] = d_nx[k];     dst[4] = d_ny[k];     dst[5] = snz * 0.5f + 0.5f;
                        dst[6] = d_orm[k][0]; dst[7] = d_orm[k][1]; dst[8] = d_orm[k][2];
                    }
                }
            }
        }
    }
    double cpu_ms = gdemo_now_ms() - t_cpu0;
    if (!ran_vk) printf("CPU Ref      : %.2f ms (%ux%u decode-to-BC7/BC5)\n", cpu_ms, w, h);

    // Per-map PSNR / MSE
    double mse_a = 0.0, mse_n = 0.0, mse_o = 0.0;
    for (size_t i = 0u; i < (size_t)w * h; ++i) {
        for (int c = 0; c < 3; ++c) {
            double da = target_9ch[i * NTBC_PBR_CH + c]     - decoded_9ch[i * NTBC_PBR_CH + c];
            double dn = target_9ch[i * NTBC_PBR_CH + 3 + c] - decoded_9ch[i * NTBC_PBR_CH + 3 + c];
            double do_ = target_9ch[i * NTBC_PBR_CH + 6 + c] - decoded_9ch[i * NTBC_PBR_CH + 6 + c];
            mse_a += da * da; mse_n += dn * dn; mse_o += do_ * do_;
        }
    }
    double denom = (double)w * (double)h * 3.0;
    mse_a /= denom; mse_n /= denom; mse_o /= denom;
    double psnr_a = (mse_a <= 1e-12) ? 99.0 : (10.0 * log10(1.0 / mse_a));
    double psnr_n = (mse_n <= 1e-12) ? 99.0 : (10.0 * log10(1.0 / mse_n));
    double psnr_o = (mse_o <= 1e-12) ? 99.0 : (10.0 * log10(1.0 / mse_o));
    printf("Quality      : Albedo=%.2f dB (MSE=%.5f) | Normal=%.2f dB (MSE=%.5f) | ORM=%.2f dB (MSE=%.5f)\n",
           psnr_a, mse_a, psnr_n, mse_n, psnr_o, mse_o);
    printf("Status       : %s (4K %.2f bpp < 8.00 bpp)\n", (bpp_4k < 8.0) ? "PASS" : "FAIL", bpp_4k);

    if (dump_ppm) write_split_ppm(dump_ppm, w, h, target_9ch, decoded_9ch);
#ifdef __APPLE__
    if (window) ntbc_macos_show_window(w, h, target_9ch, decoded_9ch);
#else
    if (window) fprintf(stderr, "ntbc-decode: --window requires macOS Cocoa/Metal\n");
#endif

    free(bc7_alb); free(bc5_nrm); free(bc7_orm); free(decoded_9ch);
    ntbc_asset_free(&asset);
    free(target_9ch);
    return (bpp_4k < 8.0) ? 0 : 1;
}
