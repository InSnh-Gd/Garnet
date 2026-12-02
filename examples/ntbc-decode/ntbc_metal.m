// Metal 4 mpp::tensor_ops::matmul2d NTBC decode-to-BCn runner + interactive split-screen viewer.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#if __has_include(<Metal/MTL4Compiler.h>)
#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4CommandQueue.h>
#import <Metal/MTL4Compiler.h>
#import <Metal/MTL4ComputeCommandEncoder.h>
#import <Metal/MTL4ComputePipeline.h>
#import <Metal/MTL4LibraryDescriptor.h>
#import <Metal/MTL4LibraryFunctionDescriptor.h>
#import <Metal/MTLTensor.h>
#define NTBC_HAS_METAL4_HEADERS 1
#else
#define NTBC_HAS_METAL4_HEADERS 0
#endif

#define GARNET_MACOS_WINDOW_IMPLEMENTATION
#include "../common/garnet_macos_window.h"
#include "../common/garnet_demo_common.h"
#include "ntbc_codec_pure.h"

typedef struct {
    uint32_t tex_w, tex_h;
    uint32_t tile_x0, tile_y0;
    uint32_t tile_bx, tile_by;
    uint32_t pad0, pad1;
    uint32_t level_w[4];
    uint32_t level_h[4];
    uint32_t level_off[4];
} NTBCMetalTileParams;

#if NTBC_HAS_METAL4_HEADERS
API_AVAILABLE(macos(26.0))
static id<MTLTensor> ntbc_make_tensor2d(id<MTLBuffer> buf, MTLTensorDataType dt,
                                        uint32_t cols, uint32_t rows) {
    const NSInteger shape[] = { (NSInteger)cols, (NSInteger)rows };
    const NSInteger strides[] = { 1, (NSInteger)cols };
    MTLTensorDescriptor *td = [MTLTensorDescriptor new];
    td.usage = MTLTensorUsageCompute;
    td.dataType = dt;
    td.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shape];
    td.strides = [[MTLTensorExtents alloc] initWithRank:2 values:strides];
    NSError *err = nil;
    return [buf newTensorWithDescriptor:td offset:0 error:&err];
}
#endif

// Runs Metal 4 matmul2d decode-to-BCn on 256x256 MALL-resident streaming pages (macOS 26+).
bool ntbc_metal4_decode(const NTBCAsset *a, const char *msl_path, uint32_t iters,
                        double *out_full_ms, double *out_tile256_ms,
                        char *out_dev_name, size_t dev_cap) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return false;
        if (out_dev_name && dev_cap)
            snprintf(out_dev_name, dev_cap, "%s", dev.name.UTF8String);

#if NTBC_HAS_METAL4_HEADERS
        if (@available(macOS 26.0, *)) {
            NSError *err = nil;
            NSString *src = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:msl_path]
                                                      encoding:NSUTF8StringEncoding error:&err];
            if (!src) return false;

            id<MTL4Compiler> compiler = [dev newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&err];
            id<MTL4CommandQueue> queue = [dev newMTL4CommandQueue];
            if (!compiler || !queue) return false;

            MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
            ld.options = [MTLCompileOptions new];
            ld.options.languageVersion = MTLLanguageVersion4_0;
            ld.source = src;
            id<MTLLibrary> lib = [compiler newLibraryWithDescriptor:ld error:&err];
            if (!lib) {
                fprintf(stderr, "ntbc-metal: MSL 4.0 compile failed: %s\n", err.localizedDescription.UTF8String);
                return false;
            }

            id<MTLComputePipelineState> (^makePipe)(NSString *) = ^id<MTLComputePipelineState>(NSString *fnName) {
                MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
                fd.library = lib; fd.name = fnName;
                MTL4ComputePipelineDescriptor *pd = [MTL4ComputePipelineDescriptor new];
                pd.computeFunctionDescriptor = fd;
                NSError *pe = nil;
                return [compiler newComputePipelineStateWithDescriptor:pd compilerTaskOptions:nil error:&pe];
            };

            id<MTLComputePipelineState> pGather = makePipe(@"ntbc_gather_latents");
            id<MTLComputePipelineState> pMat64  = makePipe(@"ntbc_matmul2d_64x64");
            id<MTLComputePipelineState> pMat16  = makePipe(@"ntbc_matmul2d_64x16");
            id<MTLComputePipelineState> pAct    = makePipe(@"ntbc_bias_selu_f32_to_f16");
            id<MTLComputePipelineState> pPack   = makePipe(@"ntbc_pack_bcn_blocks");
            if (!pGather || !pMat64 || !pMat16 || !pAct || !pPack) return false;

            // Process a single streaming tile (<= 256x256 -> 65536 texels, ~8 MiB ping-pong inside MALL).
            uint32_t tile_w = a->width < 256u ? a->width : 256u;
            uint32_t tile_h = a->height < 256u ? a->height : 256u;
            uint32_t tile_bx = tile_w / 4u, tile_by = tile_h / 4u;
            uint32_t n_tex = tile_w * tile_h;
            uint32_t n_blk = tile_bx * tile_by;

            size_t total_lat = 0u;
            uint32_t level_off[4];
            for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
                level_off[l] = (uint32_t)total_lat;
                total_lat += (size_t)a->lw[l] * a->lh[l] * kNtbcLevelCh[l];
            }
            id<MTLBuffer> bLat = [dev newBufferWithLength:total_lat * sizeof(uint16_t) options:MTLResourceStorageModeShared];
            uint16_t *lat_dst = (uint16_t *)bLat.contents;
            for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
                size_t cnt = (size_t)a->lw[l] * a->lh[l] * kNtbcLevelCh[l];
                for (size_t i = 0u; i < cnt; ++i)
                    lat_dst[level_off[l] + i] = ntbc_f32_to_f16(ntbc_fp8_e4m3_to_f32(a->latents_fp8[l][i]));
            }

            id<MTLBuffer> (^makeWeightBuf)(const uint8_t *, size_t) = ^id<MTLBuffer>(const uint8_t *src_fp8, size_t cnt) {
                id<MTLBuffer> b = [dev newBufferWithLength:cnt * sizeof(uint16_t) options:MTLResourceStorageModeShared];
                uint16_t *d = (uint16_t *)b.contents;
                for (size_t i = 0u; i < cnt; ++i) d[i] = ntbc_f32_to_f16(ntbc_fp8_e4m3_to_f32(src_fp8[i]));
                return b;
            };
            id<MTLBuffer> bW0 = makeWeightBuf(a->w_fp8.w0, NTBC_IN_DIM * NTBC_HIDDEN_DIM);
            id<MTLBuffer> bW1 = makeWeightBuf(a->w_fp8.w1, NTBC_HIDDEN_DIM * NTBC_HIDDEN_DIM);
            id<MTLBuffer> bW2 = makeWeightBuf(a->w_fp8.w2, NTBC_HIDDEN_DIM * NTBC_HIDDEN_DIM);
            id<MTLBuffer> bW3 = makeWeightBuf(a->w_fp8.w3, NTBC_HIDDEN_DIM * NTBC_OUT_DIM);
            id<MTLBuffer> bB0 = [dev newBufferWithBytes:a->w_fp8.b0 length:NTBC_HIDDEN_DIM * 2u options:MTLResourceStorageModeShared];
            id<MTLBuffer> bB1 = [dev newBufferWithBytes:a->w_fp8.b1 length:NTBC_HIDDEN_DIM * 2u options:MTLResourceStorageModeShared];
            id<MTLBuffer> bB2 = [dev newBufferWithBytes:a->w_fp8.b2 length:NTBC_HIDDEN_DIM * 2u options:MTLResourceStorageModeShared];
            id<MTLBuffer> bB3 = [dev newBufferWithBytes:a->w_fp8.b3 length:NTBC_OUT_DIM * 2u options:MTLResourceStorageModeShared];

            id<MTLBuffer> bFeat = [dev newBufferWithLength:(size_t)n_tex * NTBC_IN_DIM * 2u options:MTLResourceStorageModePrivate];
            id<MTLBuffer> bH16  = [dev newBufferWithLength:(size_t)n_tex * NTBC_HIDDEN_DIM * 2u options:MTLResourceStorageModePrivate];
            id<MTLBuffer> bH32  = [dev newBufferWithLength:(size_t)n_tex * NTBC_HIDDEN_DIM * 4u options:MTLResourceStorageModePrivate];
            id<MTLBuffer> bOut  = [dev newBufferWithLength:(size_t)n_tex * NTBC_OUT_DIM * 4u options:MTLResourceStorageModePrivate];
            id<MTLBuffer> bAlb  = [dev newBufferWithLength:(size_t)n_blk * 16u options:MTLResourceStorageModePrivate];
            id<MTLBuffer> bNrm  = [dev newBufferWithLength:(size_t)n_blk * 16u options:MTLResourceStorageModePrivate];
            id<MTLBuffer> bOrm  = [dev newBufferWithLength:(size_t)n_blk * 16u options:MTLResourceStorageModePrivate];

            id<MTLTensor> tFeat = ntbc_make_tensor2d(bFeat, MTLTensorDataTypeFloat16, NTBC_IN_DIM, n_tex);
            id<MTLTensor> tH16  = ntbc_make_tensor2d(bH16,  MTLTensorDataTypeFloat16, NTBC_HIDDEN_DIM, n_tex);
            id<MTLTensor> tH32  = ntbc_make_tensor2d(bH32,  MTLTensorDataTypeFloat32, NTBC_HIDDEN_DIM, n_tex);
            id<MTLTensor> tOut  = ntbc_make_tensor2d(bOut,  MTLTensorDataTypeFloat32, NTBC_OUT_DIM, n_tex);
            id<MTLTensor> tW0   = ntbc_make_tensor2d(bW0,   MTLTensorDataTypeFloat16, NTBC_HIDDEN_DIM, NTBC_IN_DIM);
            id<MTLTensor> tW1   = ntbc_make_tensor2d(bW1,   MTLTensorDataTypeFloat16, NTBC_HIDDEN_DIM, NTBC_HIDDEN_DIM);
            id<MTLTensor> tW2   = ntbc_make_tensor2d(bW2,   MTLTensorDataTypeFloat16, NTBC_HIDDEN_DIM, NTBC_HIDDEN_DIM);
            id<MTLTensor> tW3   = ntbc_make_tensor2d(bW3,   MTLTensorDataTypeFloat16, NTBC_OUT_DIM, NTBC_HIDDEN_DIM);

            NTBCMetalTileParams tp = {0};
            tp.tex_w = a->width; tp.tex_h = a->height;
            tp.tile_bx = tile_bx; tp.tile_by = tile_by;
            for (uint32_t l = 0u; l < 4u; ++l) { tp.level_w[l] = a->lw[l]; tp.level_h[l] = a->lh[l]; tp.level_off[l] = level_off[l]; }
            id<MTLBuffer> bTp = [dev newBufferWithBytes:&tp length:sizeof(tp) options:MTLResourceStorageModeShared];
            uint32_t n_hid = n_tex * NTBC_HIDDEN_DIM;
            id<MTLBuffer> bNHid = [dev newBufferWithBytes:&n_hid length:4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bNBlk = [dev newBufferWithBytes:&n_blk length:4 options:MTLResourceStorageModeShared];

            MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
            atd.maxBufferBindCount = 8;
            id<MTL4ArgumentTable> at = [dev newArgumentTableWithDescriptor:atd error:&err];
            id<MTL4CommandAllocator> alloc = [dev newCommandAllocator];
            id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
            id<MTLSharedEvent> ev = [dev newSharedEvent];
            uint64_t evVal = 0;

            uint32_t run_iters = iters > 0u ? iters : 1u;
            double sum_tile = 0.0;
            for (uint32_t it = 0u; it < run_iters; ++it) {
                [alloc reset];
                [cb beginCommandBufferWithAllocator:alloc];
                id<MTL4ComputeCommandEncoder> enc = [cb computeCommandEncoder];

                // Gather latents
                [enc setComputePipelineState:pGather];
                [at setAddress:bLat.gpuAddress atIndex:0];
                [at setAddress:bFeat.gpuAddress atIndex:1];
                [at setAddress:bTp.gpuAddress atIndex:2];
                [enc setArgumentTable:at];
                [enc dispatchThreadgroups:MTLSizeMake((tile_w + 7u) / 8u, (tile_h + 7u) / 8u, 1)
                    threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];

                // Layer 0..2 GEMM + SELU
                id<MTLTensor> inT[3]  = { tFeat, tH16, tH16 };
                id<MTLTensor> wT[3]   = { tW0, tW1, tW2 };
                id<MTLBuffer> bias[3] = { bB0, bB1, bB2 };
                for (int l = 0; l < 3; ++l) {
                    [enc setComputePipelineState:pMat64];
                    [at setResource:inT[l].gpuResourceID atBufferIndex:0];
                    [at setResource:wT[l].gpuResourceID atBufferIndex:1];
                    [at setResource:tH32.gpuResourceID atBufferIndex:2];
                    [enc setArgumentTable:at];
                    [enc dispatchThreadgroups:MTLSizeMake(1, n_tex / 64u, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
                    [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];

                    [enc setComputePipelineState:pAct];
                    [at setAddress:bH32.gpuAddress atIndex:0];
                    [at setAddress:bias[l].gpuAddress atIndex:1];
                    [at setAddress:bH16.gpuAddress atIndex:2];
                    [at setAddress:bNHid.gpuAddress atIndex:3];
                    [enc setArgumentTable:at];
                    [enc dispatchThreadgroups:MTLSizeMake((n_hid + 255u) / 256u, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                    [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
                }

                // Layer 3 GEMM -> pack BC7/BC5 blocks
                [enc setComputePipelineState:pMat16];
                [at setResource:tH16.gpuResourceID atBufferIndex:0];
                [at setResource:tW3.gpuResourceID atBufferIndex:1];
                [at setResource:tOut.gpuResourceID atBufferIndex:2];
                [enc setArgumentTable:at];
                [enc dispatchThreadgroups:MTLSizeMake(1, n_tex / 64u, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
                [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];

                [enc setComputePipelineState:pPack];
                [at setAddress:bOut.gpuAddress atIndex:0];
                [at setAddress:bB3.gpuAddress atIndex:1];
                [at setAddress:bAlb.gpuAddress atIndex:2];
                [at setAddress:bNrm.gpuAddress atIndex:3];
                [at setAddress:bOrm.gpuAddress atIndex:4];
                [at setAddress:bNBlk.gpuAddress atIndex:5];
                [enc setArgumentTable:at];
                [enc dispatchThreadgroups:MTLSizeMake((n_blk + 63u) / 64u, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc endEncoding];
                [cb endCommandBuffer];

                double t0 = gdemo_now_ms();
                [queue commit:&cb count:1];
                [queue signalEvent:ev value:++evVal];
                while (ev.signaledValue < evVal) { [NSThread sleepForTimeInterval:0.0001]; }
                sum_tile += gdemo_now_ms() - t0;
            }
            double tile_ms = sum_tile / (double)run_iters;
            double tiles_per_full = ((double)a->width * a->height) / ((double)tile_w * tile_h);
            if (out_tile256_ms) *out_tile256_ms = tile_ms;
            if (out_full_ms) *out_full_ms = tile_ms * tiles_per_full;
            return true;
        }
#else
        (void)a; (void)msl_path; (void)iters; (void)out_full_ms; (void)out_tile256_ms;
#endif
        return false;
    }
}

// Interactive Cocoa A/B split-screen viewer comparing Reference PBR vs NTBC-decoded BCn.
bool ntbc_macos_show_window(uint32_t w, uint32_t h, const float *ref_9ch, const float *dec_9ch) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return false;
        GDemoWindow *win = gdemo_window_create("Garnet NTBC Decode-to-BCn (Left: Ref | Right: NTBC, Keys 1/2/3/Space)", 800, 800);
        if (!win) return false;

        CAMetalLayer *layer = (__bridge CAMetalLayer *)gdemo_window_metal_layer(win);
        layer.device = dev;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLCommandQueue> queue = [dev newCommandQueue];

        uint8_t *ref_rgba = (uint8_t *)malloc((size_t)w * h * 4u);
        uint8_t *dec_rgba = (uint8_t *)malloc((size_t)w * h * 4u);
        if (!ref_rgba || !dec_rgba) { free(ref_rgba); free(dec_rgba); gdemo_window_destroy(win); return false; }

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tRef = [dev newTextureWithDescriptor:td];
        id<MTLTexture> tDec = [dev newTextureWithDescriptor:td];

        NSString *blitSrc = @""
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct VOut { float4 pos [[position]]; float2 uv; };\n"
            "vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
            "    const float2 p[4] = { {-1,-1}, {1,-1}, {-1,1}, {1,1} };\n"
            "    VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid]*0.5f + 0.5f; o.uv.y = 1.0f - o.uv.y; return o;\n"
            "}\n"
            "fragment float4 fs_split(VOut in [[stage_in]], texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]], constant float2 &cfg [[buffer(0)]]) {\n"
            "    constexpr sampler s(filter::linear);\n"
            "    float4 ca = a.sample(s, in.uv), cb = b.sample(s, in.uv);\n"
            "    if (cfg.y > 0.5f) return float4(abs(ca.rgb - cb.rgb) * 6.0f, 1.0f);\n"
            "    if (abs(in.uv.x - cfg.x) < 0.003f) return float4(1, 0.85, 0.2, 1);\n"
            "    return (in.uv.x < cfg.x) ? ca : cb;\n"
            "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:blitSrc options:nil error:&err];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_split"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        int last_mode = -1;
        GDemoWindowState st;
        while (gdemo_window_poll(win, &st)) {
            @autoreleasepool {
                int ch_base = (st.mode == 1) ? 3 : ((st.mode == 2) ? 6 : 0);
                if (ch_base != last_mode) {
                    for (size_t i = 0u; i < (size_t)w * h; ++i) {
                        ref_rgba[4 * i + 0] = gdemo_f32_to_u8(ref_9ch[i * NTBC_PBR_CH + ch_base + 0]);
                        ref_rgba[4 * i + 1] = gdemo_f32_to_u8(ref_9ch[i * NTBC_PBR_CH + ch_base + 1]);
                        ref_rgba[4 * i + 2] = gdemo_f32_to_u8(ref_9ch[i * NTBC_PBR_CH + ch_base + 2]);
                        ref_rgba[4 * i + 3] = 255;
                        dec_rgba[4 * i + 0] = gdemo_f32_to_u8(dec_9ch[i * NTBC_PBR_CH + ch_base + 0]);
                        dec_rgba[4 * i + 1] = gdemo_f32_to_u8(dec_9ch[i * NTBC_PBR_CH + ch_base + 1]);
                        dec_rgba[4 * i + 2] = gdemo_f32_to_u8(dec_9ch[i * NTBC_PBR_CH + ch_base + 2]);
                        dec_rgba[4 * i + 3] = 255;
                    }
                    [tRef replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:ref_rgba bytesPerRow:w * 4u];
                    [tDec replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:dec_rgba bytesPerRow:w * 4u];
                    last_mode = ch_base;
                }
                id<CAMetalDrawable> drw = [layer nextDrawable];
                if (!drw || !pso) continue;
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
                rp.colorAttachments[0].texture = drw.texture;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                float cfg[2] = { st.split_view ? st.split_x : 0.0f, st.alt_view ? 1.0f : 0.0f };
                [enc setRenderPipelineState:pso];
                [enc setFragmentTexture:tRef atIndex:0];
                [enc setFragmentTexture:tDec atIndex:1];
                [enc setFragmentBytes:cfg length:sizeof(cfg) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                [enc endEncoding];
                [cb presentDrawable:drw];
                [cb commit];
            }
        }
        free(ref_rgba);
        free(dec_rgba);
        gdemo_window_destroy(win);
        return true;
    }
}
