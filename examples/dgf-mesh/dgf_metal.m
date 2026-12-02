// Metal 3/4 Object + Mesh + Fragment DGF-SDK 128B block runner (headless benchmark & interactive Cocoa window).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#define GARNET_MACOS_WINDOW_IMPLEMENTATION
#include "../common/garnet_macos_window.h"
#include "../common/garnet_demo_common.h"
#include "dgf_block_pure.h"

typedef struct {
    float    mvp[16];
    float    frustum_planes[24];
    uint32_t num_blocks;
    uint32_t show_clusters;
    uint32_t pad0;
    uint32_t pad1;
} DGFMetalUniforms;

static void dgf_metal_extract_planes(const float m[16], float planes[24]) {
    const float rows[4][4] = {
        { m[0], m[4], m[8],  m[12] },
        { m[1], m[5], m[9],  m[13] },
        { m[2], m[6], m[10], m[14] },
        { m[3], m[7], m[11], m[15] },
    };
    float p[6][4];
    for (int i = 0; i < 4; ++i) {
        p[0][i] = rows[3][i] + rows[0][i];
        p[1][i] = rows[3][i] - rows[0][i];
        p[2][i] = rows[3][i] + rows[1][i];
        p[3][i] = rows[3][i] - rows[1][i];
        p[4][i] = rows[2][i];
        p[5][i] = rows[3][i] - rows[2][i];
    }
    for (int j = 0; j < 6; ++j) {
        float l = sqrtf(p[j][0]*p[j][0] + p[j][1]*p[j][1] + p[j][2]*p[j][2]);
        float inv = (l > 1e-8f) ? (1.0f / l) : 1.0f;
        for (int i = 0; i < 4; ++i) planes[j * 4 + i] = p[j][i] * inv;
    }
}

static id<MTLRenderPipelineState> dgf_metal_build_pso(id<MTLDevice> dev, const char *msl_path,
                                                      MTLPixelFormat color_fmt) {
    NSError *err = nil;
    NSString *src = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:msl_path]
                                              encoding:NSUTF8StringEncoding error:&err];
    if (!src) {
        fprintf(stderr, "dgf-metal: cannot read %s: %s\n", msl_path, err.localizedDescription.UTF8String);
        return nil;
    }
    MTLCompileOptions *opts = [MTLCompileOptions new];
    opts.languageVersion = MTLLanguageVersion3_0;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
    if (!lib) {
        fprintf(stderr, "dgf-metal: MSL compile failed: %s\n", err.localizedDescription.UTF8String);
        return nil;
    }
    MTLMeshRenderPipelineDescriptor *desc = [MTLMeshRenderPipelineDescriptor new];
    desc.objectFunction = [lib newFunctionWithName:@"dgf_object"];
    desc.meshFunction = [lib newFunctionWithName:@"dgf_mesh"];
    desc.fragmentFunction = [lib newFunctionWithName:@"dgf_fragment"];
    desc.colorAttachments[0].pixelFormat = color_fmt;
    desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    desc.payloadMemoryLength = 32u * sizeof(uint32_t);
    desc.maxTotalThreadsPerObjectThreadgroup = 32;
    desc.maxTotalThreadsPerMeshThreadgroup = 64;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithMeshDescriptor:desc options:0 reflection:nil error:&err];
    if (!pso) {
        fprintf(stderr, "dgf-metal: pipeline create failed: %s\n", err.localizedDescription.UTF8String);
    }
    return pso;
}

bool dgf_metal_run(const DGFEncodedMesh *enc, const char *msl_path,
                   uint32_t width, uint32_t height, uint32_t frames,
                   bool interactive, bool show_clusters, const char *dump_ppm,
                   double *out_gpu_ms, char *out_dev_name, size_t dev_cap) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return false;
        if (out_dev_name && dev_cap)
            snprintf(out_dev_name, dev_cap, "%s", dev.name.UTF8String);

        MTLPixelFormat fmt = interactive ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = dgf_metal_build_pso(dev, msl_path, fmt);
        if (!pso) return false;

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLCommandQueue> queue = [dev newCommandQueue];

        id<MTLBuffer> blkBuf = [dev newBufferWithBytes:enc->blocks
                                                length:(NSUInteger)enc->num_blocks * sizeof(DGFBlock)
                                               options:MTLResourceStorageModeShared];
        id<MTLBuffer> bndBuf = [dev newBufferWithBytes:enc->bounds
                                                length:(NSUInteger)enc->num_blocks * sizeof(DGFBlockBounds)
                                               options:MTLResourceStorageModeShared];
        id<MTLBuffer> uniBuf = [dev newBufferWithLength:sizeof(DGFMetalUniforms)
                                                options:MTLResourceStorageModeShared];

        MTLTextureDescriptor *ddesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                         width:width height:height mipmapped:NO];
        ddesc.usage = MTLTextureUsageRenderTarget;
        ddesc.storageMode = MTLStorageModePrivate;
        id<MTLTexture> depthTex = [dev newTextureWithDescriptor:ddesc];

        uint32_t obj_groups = (enc->num_blocks + 31u) / 32u;

        if (interactive) {
            GDemoWindow *win = gdemo_window_create("Garnet DGF-SDK 128B Mesh Shader (Metal 3/4)", width, height);
            if (!win) return false;
            CAMetalLayer *layer = (__bridge CAMetalLayer *)gdemo_window_metal_layer(win);
            layer.device = dev;
            layer.pixelFormat = MTLPixelFormatBGRA8Unorm;

            GDemoWindowState st;
            while (gdemo_window_poll(win, &st)) {
                @autoreleasepool {
                    if (st.width != depthTex.width || st.height != depthTex.height) {
                        ddesc.width = st.width; ddesc.height = st.height;
                        depthTex = [dev newTextureWithDescriptor:ddesc];
                    }
                    id<CAMetalDrawable> drw = [layer nextDrawable];
                    if (!drw) continue;

                    float cx = st.distance * cosf(st.pitch) * sinf(st.yaw);
                    float cy = st.distance * sinf(st.pitch);
                    float cz = st.distance * cosf(st.pitch) * cosf(st.yaw);
                    GDemoMat4 proj = gdemo_mat4_perspective(0.85f, (float)st.width / (float)st.height, 0.05f, 100.0f);
                    GDemoMat4 view = gdemo_mat4_lookat(gdemo_v3(cx, cy, cz), gdemo_v3(0, 0, 0), gdemo_v3(0, 1, 0));
                    GDemoMat4 mvp = gdemo_mat4_mul(proj, view);
                    DGFMetalUniforms *u = (DGFMetalUniforms *)uniBuf.contents;
                    memcpy(u->mvp, mvp.m, sizeof(u->mvp));
                    dgf_metal_extract_planes(u->mvp, u->frustum_planes);
                    u->num_blocks = enc->num_blocks;
                    u->show_clusters = (show_clusters ^ st.alt_view) ? 1u : 0u;

                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor new];
                    rpd.colorAttachments[0].texture = drw.texture;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.07, 0.10, 1.0);
                    rpd.depthAttachment.texture = depthTex;
                    rpd.depthAttachment.loadAction = MTLLoadActionClear;
                    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
                    rpd.depthAttachment.clearDepth = 1.0;

                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    id<MTLRenderCommandEncoder> enc_r = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc_r setRenderPipelineState:pso];
                    [enc_r setDepthStencilState:dss];
                    [enc_r setObjectBuffer:bndBuf offset:0 atIndex:0];
                    [enc_r setObjectBuffer:uniBuf offset:0 atIndex:1];
                    [enc_r setMeshBuffer:blkBuf offset:0 atIndex:0];
                    [enc_r setMeshBuffer:uniBuf offset:0 atIndex:1];
                    [enc_r setFragmentBuffer:uniBuf offset:0 atIndex:1];
                    [enc_r drawMeshThreadgroups:MTLSizeMake(obj_groups, 1, 1)
                    threadsPerObjectThreadgroup:MTLSizeMake(32, 1, 1)
                      threadsPerMeshThreadgroup:MTLSizeMake(64, 1, 1)];
                    [enc_r endEncoding];
                    [cb presentDrawable:drw];
                    [cb commit];
                }
            }
            gdemo_window_destroy(win);
            if (out_gpu_ms) *out_gpu_ms = 0.0;
            return true;
        }

        // Headless offscreen benchmark
        MTLTextureDescriptor *cdesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                         width:width height:height mipmapped:NO];
        cdesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        cdesc.storageMode = MTLStorageModePrivate;
        id<MTLTexture> colorTex = [dev newTextureWithDescriptor:cdesc];
        id<MTLBuffer> readback = [dev newBufferWithLength:(NSUInteger)width * height * 4u
                                                  options:MTLResourceStorageModeShared];

        GDemoMat4 proj = gdemo_mat4_perspective(0.85f, (float)width / (float)height, 0.05f, 100.0f);
        GDemoMat4 view = gdemo_mat4_lookat(gdemo_v3(2.2f, 1.4f, 2.2f), gdemo_v3(0, 0, 0), gdemo_v3(0, 1, 0));
        GDemoMat4 mvp = gdemo_mat4_mul(proj, view);
        DGFMetalUniforms *u = (DGFMetalUniforms *)uniBuf.contents;
        memcpy(u->mvp, mvp.m, sizeof(u->mvp));
        dgf_metal_extract_planes(u->mvp, u->frustum_planes);
        u->num_blocks = enc->num_blocks;
        u->show_clusters = show_clusters ? 1u : 0u;

        double total_ms = 0.0;
        uint32_t run_frames = frames > 0u ? frames : 1u;
        for (uint32_t f = 0u; f < run_frames; ++f) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor new];
            rpd.colorAttachments[0].texture = colorTex;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.07, 0.10, 1.0);
            rpd.depthAttachment.texture = depthTex;
            rpd.depthAttachment.loadAction = MTLLoadActionClear;
            rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
            rpd.depthAttachment.clearDepth = 1.0;

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc_r = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc_r setRenderPipelineState:pso];
            [enc_r setDepthStencilState:dss];
            [enc_r setObjectBuffer:bndBuf offset:0 atIndex:0];
            [enc_r setObjectBuffer:uniBuf offset:0 atIndex:1];
            [enc_r setMeshBuffer:blkBuf offset:0 atIndex:0];
            [enc_r setMeshBuffer:uniBuf offset:0 atIndex:1];
            [enc_r setFragmentBuffer:uniBuf offset:0 atIndex:1];
            [enc_r drawMeshThreadgroups:MTLSizeMake(obj_groups, 1, 1)
            threadsPerObjectThreadgroup:MTLSizeMake(32, 1, 1)
              threadsPerMeshThreadgroup:MTLSizeMake(64, 1, 1)];
            [enc_r endEncoding];

            if (dump_ppm && f + 1u == run_frames) {
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromTexture:colorTex sourceSlice:0 sourceLevel:0
                         sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                             toBuffer:readback destinationOffset:0
                 destinationBytesPerRow:(NSUInteger)width * 4u
               destinationBytesPerImage:(NSUInteger)width * height * 4u];
                [blit endEncoding];
            }
            double t0 = gdemo_now_ms();
            [cb commit];
            [cb waitUntilCompleted];
            double dt = (cb.GPUEndTime > cb.GPUStartTime) ? (cb.GPUEndTime - cb.GPUStartTime) * 1000.0 : (gdemo_now_ms() - t0);
            total_ms += dt;
        }
        if (out_gpu_ms) *out_gpu_ms = total_ms / (double)run_frames;

        if (dump_ppm) {
            const uint8_t *rgba = (const uint8_t *)readback.contents;
            uint8_t *rgb = (uint8_t *)malloc((size_t)width * height * 3u);
            if (rgb) {
                for (size_t i = 0; i < (size_t)width * height; ++i) {
                    rgb[3 * i + 0] = rgba[4 * i + 0];
                    rgb[3 * i + 1] = rgba[4 * i + 1];
                    rgb[3 * i + 2] = rgba[4 * i + 2];
                }
                gdemo_write_ppm(dump_ppm, width, height, rgb);
                free(rgb);
            }
        }
        return true;
    }
}
