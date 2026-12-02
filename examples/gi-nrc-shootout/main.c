#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../common/garnet_demo_common.h"
#include "gi_nrc_common_pure.h"
#include "gi_nrc_vulkan.h"

#ifdef __APPLE__
extern bool ginrc_macos_run_window(uint32_t w, uint32_t h);
#endif

static void write_ab_ppm(const char *path, uint32_t w, uint32_t h,
                         const uint8_t *gi_u8, const uint8_t *nrc_u8) {
    uint8_t *out = (uint8_t *)malloc((size_t)w * h * 3u);
    if (!out) return;
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            size_t idx = ((size_t)y * w + x) * 3u;
            if (x == w / 2u) {
                out[idx + 0] = 255; out[idx + 1] = 215; out[idx + 2] = 50;
            } else {
                const uint8_t *src = (x < w / 2u) ? gi_u8 : nrc_u8;
                out[idx + 0] = src[idx + 0];
                out[idx + 1] = src[idx + 1];
                out[idx + 2] = src[idx + 2];
            }
        }
    }
    gdemo_write_ppm(path, w, h, out);
    free(out);
}

int main(int argc, char **argv) {
    bool window = gdemo_arg_has(argc, argv, "--window");
    const char *dump_ppm = gdemo_arg_str(argc, argv, "--dump-ppm", NULL);
    const char *shader_dir = gdemo_arg_str(argc, argv, "--shader-dir", "examples/gi-nrc-shootout/shaders");
    uint32_t w = gdemo_arg_u32(argc, argv, "--width", 96u);
    uint32_t h = gdemo_arg_u32(argc, argv, "--height", 96u);
    uint32_t frames = gdemo_arg_u32(argc, argv, "--frames", 24u);
    uint32_t jump_frame = gdemo_arg_u32(argc, argv, "--light-jump", 12u);
    uint32_t train_n = gdemo_arg_u32(argc, argv, "--train-samples", 512u);

    if (window) {
#ifdef __APPLE__
        return ginrc_macos_run_window(w, h) ? 0 : 1;
#else
        fprintf(stderr, "gi-nrc-shootout: --window requires macOS Cocoa/Metal; running headless A/B shootout\n");
#endif
    }

    GiNrcScene sc0 = ginrc_scene_make(false);
    GiNrcScene sc1 = ginrc_scene_make(true);

    size_t npix3 = (size_t)w * h * 3u;
    float *ref0_hdr = (float *)malloc(npix3 * sizeof(float));
    float *ref1_hdr = (float *)malloc(npix3 * sizeof(float));
    float *gi_hdr   = (float *)malloc(npix3 * sizeof(float));
    float *nrc_hdr  = (float *)malloc(npix3 * sizeof(float));
    float *gi_ema   = (float *)calloc(npix3, sizeof(float));
    float *nrc_ema  = (float *)calloc(npix3, sizeof(float));
    uint8_t *ref0_u8 = (uint8_t *)malloc(npix3);
    uint8_t *ref1_u8 = (uint8_t *)malloc(npix3);
    uint8_t *gi_u8   = (uint8_t *)malloc(npix3);
    uint8_t *nrc_u8  = (uint8_t *)malloc(npix3);
    if (!ref0_hdr || !ref1_hdr || !gi_hdr || !nrc_hdr || !gi_ema || !nrc_ema ||
        !ref0_u8 || !ref1_u8 || !gi_u8 || !nrc_u8)
        return 1;

    // Ground truth CPU reference path tracer for both pre-jump and post-jump lighting.
    ginrc_render_reference(&sc0, w, h, 32u, ref0_hdr);
    ginrc_render_reference(&sc1, w, h, 32u, ref1_hdr);
    ginrc_tonemap_reinhard_u8(ref0_hdr, w, h, ref0_u8);
    ginrc_tonemap_reinhard_u8(ref1_hdr, w, h, ref1_u8);

    GiHashCache gi;
    if (!gi_cache_init(&gi, 16384u, 0.12f)) return 1;
    NrcModel nrc;
    if (!nrc_model_init(&nrc)) return 1;

    double gi_cpu_ms = 0.0, nrc_cpu_ms = 0.0;
    double gi_psnr_pre = 0.0, nrc_psnr_pre = 0.0;
    double gi_psnr_post = 0.0, nrc_psnr_post = 0.0;
    double gi_mse_post = 0.0, nrc_mse_post = 0.0;

    // Track per-frame post-jump PSNR to compute convergence frames to within 1.5 dB of final steady state.
    uint32_t post_n = (frames > jump_frame) ? (frames - jump_frame) : 0u;
    double *gi_post_curve = post_n ? (double *)calloc(post_n, sizeof(double)) : NULL;
    double *nrc_post_curve = post_n ? (double *)calloc(post_n, sizeof(double)) : NULL;

    for (uint32_t f = 0u; f < frames; ++f) {
        const GiNrcScene *sc = (f < jump_frame) ? &sc0 : &sc1;
        if (f == jump_frame) {
            // Reset display temporal accumulator at abrupt scene cut to measure pure cache recovery.
            memset(gi_ema, 0, npix3 * sizeof(float));
            memset(nrc_ema, 0, npix3 * sizeof(float));
        }
        double t0 = gdemo_now_ms();
        gi_cache_render_frame(&gi, sc, w, h, f, gi_hdr);
        gi_cpu_ms += gdemo_now_ms() - t0;

        double t1 = gdemo_now_ms();
        (void)nrc_render_frame(&nrc, sc, w, h, f, train_n, nrc_hdr);
        nrc_cpu_ms += gdemo_now_ms() - t1;

        uint32_t seg_f = (f < jump_frame) ? f : (f - jump_frame);
        float blend = (seg_f < 4u) ? (1.0f / (float)(seg_f + 1u)) : 0.25f;
        for (size_t i = 0u; i < npix3; ++i) {
            gi_ema[i]  = (1.0f - blend) * gi_ema[i]  + blend * gi_hdr[i];
            nrc_ema[i] = (1.0f - blend) * nrc_ema[i] + blend * nrc_hdr[i];
        }
        ginrc_tonemap_reinhard_u8(gi_ema, w, h, gi_u8);
        ginrc_tonemap_reinhard_u8(nrc_ema, w, h, nrc_u8);

        const uint8_t *ref_u8 = (f < jump_frame) ? ref0_u8 : ref1_u8;
        GDemoQuality qg = gdemo_quality_u8(ref_u8, gi_u8, npix3);
        GDemoQuality qn = gdemo_quality_u8(ref_u8, nrc_u8, npix3);
        if (f + 1u == jump_frame) {
            gi_psnr_pre = qg.psnr_db;
            nrc_psnr_pre = qn.psnr_db;
        }
        if (f >= jump_frame && gi_post_curve && nrc_post_curve) {
            gi_post_curve[f - jump_frame] = qg.psnr_db;
            nrc_post_curve[f - jump_frame] = qn.psnr_db;
        }
        if (f + 1u == frames) {
            gi_psnr_post = qg.psnr_db; gi_mse_post = qg.mse;
            nrc_psnr_post = qn.psnr_db; nrc_mse_post = qn.mse;
        }
    }

    uint32_t gi_conv_frames = post_n, nrc_conv_frames = post_n;
    for (uint32_t i = 0u; i < post_n; ++i) {
        if (gi_conv_frames == post_n && gi_post_curve[i] >= gi_psnr_post - 1.5) gi_conv_frames = i + 1u;
        if (nrc_conv_frames == post_n && nrc_post_curve[i] >= nrc_psnr_post - 1.5) nrc_conv_frames = i + 1u;
    }

    // Run live Vulkan 1.4 compute shootout benchmark if GPU + SPIR-V available.
    GiNrcGpuMetrics gpu_m;
    bool ran_gpu = ginrc_vulkan_benchmark(&sc1, shader_dir, w, h, train_n, 8u, &gpu_m);

    double gi_vram_kib = (double)((size_t)gi.capacity * sizeof(GiHashCell)) / 1024.0;
    double nrc_vram_kib = (double)nrc_model_vram_bytes() / 1024.0;

    printf("=== Garnet GI-1.2 Hash Radiance Cache vs Batched WMMA Online NRC Shootout ===\n");
    printf("Scene        : %ux%u indoor Cornell/pillar/specular sphere | %u frames (light jump @ frame %u)\n",
           w, h, frames, jump_frame);
    if (ran_gpu)
        printf("Vulkan 1.4   : %s (GI=%.3f ms | NRC train=%.3f ms + infer=%.3f ms = %.3f ms)\n",
               gpu_m.device_name, gpu_m.gi_gpu_ms, gpu_m.nrc_train_gpu_ms, gpu_m.nrc_infer_gpu_ms,
               gpu_m.nrc_train_gpu_ms + gpu_m.nrc_infer_gpu_ms);
    else
        printf("CPU Ref Mode : live Vulkan GPU inactive; showing CPU reference timing + exact quality metrics\n");

    printf("\n| Method                   | Time (ms/f) | Cache VRAM | Pre-Jump PSNR | Post-Jump PSNR | Post MSE | Conv Frames |\n");
    printf("|--------------------------|-------------|------------|---------------|----------------|----------|-------------|\n");
    printf("| Mode A: GI-1.2 HashGrid  | %11.3f | %7.1f KiB | %10.2f dB | %11.2f dB | %8.5f | %11u |\n",
           ran_gpu ? gpu_m.gi_gpu_ms : (gi_cpu_ms / (double)frames),
           gi_vram_kib, gi_psnr_pre, gi_psnr_post, gi_mse_post, gi_conv_frames);
    printf("| Mode B: WMMA Online NRC  | %11.3f | %7.1f KiB | %10.2f dB | %11.2f dB | %8.5f | %11u |\n",
           ran_gpu ? (gpu_m.nrc_train_gpu_ms + gpu_m.nrc_infer_gpu_ms) : (nrc_cpu_ms / (double)frames),
           nrc_vram_kib, nrc_psnr_pre, nrc_psnr_post, nrc_mse_post, nrc_conv_frames);

    bool pass = (gi_psnr_post > 20.0 && nrc_psnr_post > 20.0);
    printf("\nStatus       : %s\n", pass ? "PASS" : "FAIL");

    if (dump_ppm) write_ab_ppm(dump_ppm, w, h, gi_u8, nrc_u8);

    free(gi_post_curve); free(nrc_post_curve);
    gi_cache_free(&gi); nrc_model_free(&nrc);
    free(ref0_hdr); free(ref1_hdr); free(gi_hdr); free(nrc_hdr);
    free(gi_ema); free(nrc_ema);
    free(ref0_u8); free(ref1_u8); free(gi_u8); free(nrc_u8);
    return pass ? 0 : 1;
}
