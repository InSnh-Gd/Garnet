#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../common/garnet_demo_common.h"
#include "dgf_block_pure.h"
#include "dgf_vulkan.h"

#ifdef __APPLE__
extern bool dgf_metal_run(const DGFEncodedMesh *enc, const char *msl_path,
                          uint32_t width, uint32_t height, uint32_t frames,
                          bool interactive, bool show_clusters, const char *dump_ppm,
                          double *out_gpu_ms, char *out_dev_name, size_t dev_cap);
#endif

// Deterministic CPU software rasterizer over decoded 128B DGF blocks (for Linux/CI headless --dump-ppm).
static double dgf_cpu_raster_reference(const DGFEncodedMesh *enc, uint32_t w, uint32_t h,
                                       bool show_clusters, const char *dump_ppm) {
    double t0 = gdemo_now_ms();
    uint8_t *rgb = dump_ppm ? (uint8_t *)malloc((size_t)w * h * 3u) : NULL;
    float *zbuf = dump_ppm ? (float *)malloc((size_t)w * h * sizeof(float)) : NULL;
    if (rgb && zbuf) {
        for (size_t i = 0; i < (size_t)w * h; ++i) {
            rgb[3 * i + 0] = 15; rgb[3 * i + 1] = 18; rgb[3 * i + 2] = 26;
            zbuf[i] = 1.0f;
        }
    }
    GDemoMat4 proj = gdemo_mat4_perspective(0.85f, (float)w / (float)h, 0.05f, 100.0f);
    GDemoMat4 view = gdemo_mat4_lookat(gdemo_v3(2.2f, 1.4f, 2.2f), gdemo_v3(0, 0, 0), gdemo_v3(0, 1, 0));
    GDemoMat4 mvp = gdemo_mat4_mul(proj, view);
    GDemoVec3 ldir = gdemo_v3_norm(gdemo_v3(0.55f, 0.75f, 0.35f));

    uint64_t decoded_tris = 0u;
    for (uint32_t b = 0u; b < enc->num_blocks; ++b) {
        DGFDecodedBlock dec;
        if (!dgf_decode_block(&enc->blocks[b], &dec)) continue;
        decoded_tris += dec.header.num_tris;
        if (!rgb || !zbuf) continue;

        float sx[DGF_MAX_VERTS], sy[DGF_MAX_VERTS], sz[DGF_MAX_VERTS];
        for (uint32_t v = 0u; v < dec.header.num_verts; ++v) {
            float x = dec.verts[v][0], y = dec.verts[v][1], z = dec.verts[v][2];
            float cx = mvp.m[0]*x + mvp.m[4]*y + mvp.m[8]*z + mvp.m[12];
            float cy = mvp.m[1]*x + mvp.m[5]*y + mvp.m[9]*z + mvp.m[13];
            float cz = mvp.m[2]*x + mvp.m[6]*y + mvp.m[10]*z + mvp.m[14];
            float cw = mvp.m[3]*x + mvp.m[7]*y + mvp.m[11]*z + mvp.m[15];
            float iw = (fabsf(cw) > 1e-6f) ? (1.0f / cw) : 1.0f;
            sx[v] = (cx * iw * 0.5f + 0.5f) * (float)w;
            sy[v] = (0.5f - cy * iw * 0.5f) * (float)h;
            sz[v] = cz * iw;
        }
        uint32_t ch = (b * 2654435761u) ^ (b >> 13u);
        float br = show_clusters ? ((float)(ch & 255u) / 255.0f * 0.75f + 0.20f) : 0.76f;
        float bg = show_clusters ? ((float)((ch >> 8) & 255u) / 255.0f * 0.75f + 0.20f) : 0.80f;
        float bb = show_clusters ? ((float)((ch >> 16) & 255u) / 255.0f * 0.75f + 0.20f) : 0.86f;

        for (uint32_t t = 0u; t < dec.header.num_tris; ++t) {
            uint8_t i0 = dec.tris[t][0], i1 = dec.tris[t][1], i2 = dec.tris[t][2];
            GDemoVec3 p0 = gdemo_v3(dec.verts[i0][0], dec.verts[i0][1], dec.verts[i0][2]);
            GDemoVec3 p1 = gdemo_v3(dec.verts[i1][0], dec.verts[i1][1], dec.verts[i1][2]);
            GDemoVec3 p2 = gdemo_v3(dec.verts[i2][0], dec.verts[i2][1], dec.verts[i2][2]);
            GDemoVec3 n = gdemo_v3_norm(gdemo_v3_cross(gdemo_v3_sub(p1, p0), gdemo_v3_sub(p2, p0)));
            float shade = 0.20f + 0.80f * fmaxf(fabsf(gdemo_v3_dot(n, ldir)), 0.12f);
            uint8_t cr = gdemo_f32_to_u8(br * shade);
            uint8_t cg = gdemo_f32_to_u8(bg * shade);
            uint8_t cb = gdemo_f32_to_u8(bb * shade);

            float x0 = sx[i0], y0 = sy[i0], x1 = sx[i1], y1 = sy[i1], x2 = sx[i2], y2 = sy[i2];
            float area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
            if (fabsf(area) < 1e-4f) continue;
            float inv_a = 1.0f / area;
            int minx = (int)floorf(fminf(x0, fminf(x1, x2)));
            int maxx = (int)ceilf(fmaxf(x0, fmaxf(x1, x2)));
            int miny = (int)floorf(fminf(y0, fminf(y1, y2)));
            int maxy = (int)ceilf(fmaxf(y0, fmaxf(y1, y2)));
            if (minx < 0) minx = 0;
            if (miny < 0) miny = 0;
            if (maxx >= (int)w) maxx = (int)w - 1;
            if (maxy >= (int)h) maxy = (int)h - 1;
            for (int py = miny; py <= maxy; ++py) {
                for (int px = minx; px <= maxx; ++px) {
                    float fx = (float)px + 0.5f, fy = (float)py + 0.5f;
                    float w0 = ((x1 - fx) * (y2 - fy) - (y1 - fy) * (x2 - fx)) * inv_a;
                    float w1 = ((x2 - fx) * (y0 - fy) - (y2 - fy) * (x0 - fx)) * inv_a;
                    float w2 = 1.0f - w0 - w1;
                    if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                        float z = w0 * sz[i0] + w1 * sz[i1] + w2 * sz[i2];
                        size_t idx = (size_t)py * w + (size_t)px;
                        if (z >= 0.0f && z < zbuf[idx]) {
                            zbuf[idx] = z;
                            rgb[3 * idx + 0] = cr;
                            rgb[3 * idx + 1] = cg;
                            rgb[3 * idx + 2] = cb;
                        }
                    }
                }
            }
        }
    }
    (void)decoded_tris;
    if (dump_ppm && rgb) gdemo_write_ppm(dump_ppm, w, h, rgb);
    free(rgb);
    free(zbuf);
    return gdemo_now_ms() - t0;
}

int main(int argc, char **argv) {
    bool window = gdemo_arg_has(argc, argv, "--window");
    bool show_clusters = gdemo_arg_has(argc, argv, "--clusters");
    const char *mesh_path = gdemo_arg_str(argc, argv, "--mesh", NULL);
    const char *api = gdemo_arg_str(argc, argv, "--api", "both");
    const char *dump_ppm = gdemo_arg_str(argc, argv, "--dump-ppm", NULL);
    const char *shader_dir = gdemo_arg_str(argc, argv, "--shader-dir", "examples/dgf-mesh/shaders");
    uint32_t target_tris = gdemo_arg_u32(argc, argv, "--tris", 120000u);
    uint32_t width = gdemo_arg_u32(argc, argv, "--width", 640u);
    uint32_t height = gdemo_arg_u32(argc, argv, "--height", 480u);
    uint32_t frames = gdemo_arg_u32(argc, argv, "--frames", 16u);

    DGFMesh mesh;
    double t_gen0 = gdemo_now_ms();
    bool loaded = mesh_path ? dgf_load_obj(mesh_path, &mesh) : dgf_generate_displaced_torus(target_tris, &mesh);
    if (!loaded) {
        fprintf(stderr, "dgf-mesh: failed to load/generate mesh\n");
        return 1;
    }
    double gen_ms = gdemo_now_ms() - t_gen0;

    double t_enc0 = gdemo_now_ms();
    DGFEncodedMesh enc;
    if (!dgf_encode_mesh(&mesh, 0, &enc)) {
        fprintf(stderr, "dgf-mesh: DGF 128B encoding failed\n");
        dgf_mesh_free(&mesh);
        return 1;
    }
    double enc_ms = gdemo_now_ms() - t_enc0;

    double raw_bytes = (double)mesh.num_verts * 12.0 + (double)mesh.num_tris * 12.0;
    double dgf_bytes = (double)((size_t)enc.num_blocks * DGF_BLOCK_BYTES);
    double b_per_tri = dgf_bytes / (double)enc.total_tris;
    double comp_ratio = raw_bytes / dgf_bytes;

    printf("=== Garnet DGF-SDK 128B Dense Geometry Demo ===\n");
    printf("Source       : %s (%u verts, %u tris, gen=%.1f ms, encode=%.1f ms)\n",
           mesh_path ? mesh_path : "procedural displaced torus",
           mesh.num_verts, mesh.num_tris, gen_ms, enc_ms);
    printf("Raw FP32+u32 : %.2f MiB (%.2f B/tri)\n", raw_bytes / (1024.0 * 1024.0), raw_bytes / (double)mesh.num_tris);
    printf("DGF 128B     : %.2f MiB (%u blocks, %.2f tris/block, %.2f B/tri, %.2fx compression)\n",
           dgf_bytes / (1024.0 * 1024.0), enc.num_blocks,
           (double)enc.total_tris / (double)enc.num_blocks, b_per_tri, comp_ratio);

    bool want_vk = strcmp(api, "vulkan") == 0 || strcmp(api, "both") == 0;
    bool want_mtl = strcmp(api, "metal") == 0 || strcmp(api, "both") == 0;
    bool any_gpu = false;

    if (want_vk && !window) {
        DGFRunMetrics vk_m;
        if (dgf_vulkan_run_headless(&enc, shader_dir, width, height, frames, show_clusters, dump_ppm, &vk_m)) {
            printf("Vulkan 1.4   : %.3f ms/frame [%s] (upload=%.2f ms)\n",
                   vk_m.gpu_ms_per_frame, vk_m.device_name, vk_m.decode_upload_ms);
            any_gpu = true;
        }
    }

#ifdef __APPLE__
    if (want_mtl) {
        char msl_path[512];
        snprintf(msl_path, sizeof(msl_path), "%s/dgf_mesh.metal", shader_dir);
        double mtl_ms = 0.0;
        char mtl_dev[128] = {0};
        if (dgf_metal_run(&enc, msl_path, width, height, frames, window, show_clusters,
                          any_gpu ? NULL : dump_ppm, &mtl_ms, mtl_dev, sizeof(mtl_dev))) {
            if (!window)
                printf("Metal 3/4    : %.3f ms/frame [%s]\n", mtl_ms, mtl_dev);
            any_gpu = true;
        }
    }
#else
    (void)want_mtl;
    if (window) {
        fprintf(stderr, "dgf-mesh: --window requires macOS Cocoa/Metal; running headless CPU reference\n");
    }
#endif

    if (!any_gpu && !window) {
        double cpu_ms = dgf_cpu_raster_reference(&enc, width, height, show_clusters, dump_ppm);
        printf("CPU Ref      : %.2f ms (decoded %u blocks; live GPU backend inactive on host)\n",
               cpu_ms, enc.num_blocks);
    }

    printf("Status       : %s (target < 3.50 B/tri)\n", (b_per_tri < 3.5) ? "PASS" : "FAIL");
    dgf_encoded_free(&enc);
    dgf_mesh_free(&mesh);
    return (b_per_tri < 3.5) ? 0 : 1;
}
