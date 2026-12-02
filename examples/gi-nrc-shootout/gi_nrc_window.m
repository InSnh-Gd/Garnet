// Interactive macOS Cocoa + Metal live A/B shootout viewer (Keys: 1=GI-1.2, 2=NRC, 3/Space=Split, L=Light jump).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#define GARNET_MACOS_WINDOW_IMPLEMENTATION
#include "../common/garnet_macos_window.h"
#include "../common/garnet_demo_common.h"
#include "gi_nrc_common_pure.h"

bool ginrc_macos_run_window(uint32_t w, uint32_t h) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return false;
        GDemoWindow *win = gdemo_window_create("Garnet GI-1.2 vs Online NRC Shootout [1:GI 2:NRC 3/Space:Split L:LightJump]", 768, 768);
        if (!win) return false;

        CAMetalLayer *layer = (__bridge CAMetalLayer *)gdemo_window_metal_layer(win);
        layer.device = dev;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLCommandQueue> queue = [dev newCommandQueue];

        NSString *src = @""
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct VOut { float4 pos [[position]]; float2 uv; };\n"
            "vertex VOut vs_q(uint vid [[vertex_id]]) {\n"
            "    const float2 p[4] = { {-1,-1}, {1,-1}, {-1,1}, {1,1} };\n"
            "    VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid]*0.5f + 0.5f; o.uv.y = 1.0f - o.uv.y; return o;\n"
            "}\n"
            "fragment float4 fs_ab(VOut in [[stage_in]], texture2d<float> gi [[texture(0)]], texture2d<float> nrc [[texture(1)]], constant float4 &cfg [[buffer(0)]]) {\n"
            "    constexpr sampler s(filter::linear);\n"
            "    float4 a = gi.sample(s, in.uv), b = nrc.sample(s, in.uv);\n"
            "    int mode = int(cfg.x + 0.5f);\n"
            "    if (mode == 0) return a;\n"
            "    if (mode == 1) return b;\n"
            "    if (abs(in.uv.x - cfg.y) < 0.004f) return float4(1, 0.85, 0.2, 1);\n"
            "    return (in.uv.x < cfg.y) ? a : b;\n"
            "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_q"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_ab"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tGi = [dev newTextureWithDescriptor:td];
        id<MTLTexture> tNrc = [dev newTextureWithDescriptor:td];

        GiHashCache gi; gi_cache_init(&gi, 8192u, 0.12f);
        NrcModel nrc; nrc_model_init(&nrc);
        bool jumped = false;
        GiNrcScene sc = ginrc_scene_make(jumped);

        float *gi_hdr = (float *)malloc((size_t)w * h * 3u * sizeof(float));
        float *nrc_hdr = (float *)malloc((size_t)w * h * 3u * sizeof(float));
        uint8_t *gi_u8 = (uint8_t *)malloc((size_t)w * h * 3u);
        uint8_t *nrc_u8 = (uint8_t *)malloc((size_t)w * h * 3u);
        uint8_t *rgba = (uint8_t *)malloc((size_t)w * h * 4u);

        uint32_t frame = 0u;
        GDemoWindowState st;
        st.mode = 2; st.split_view = true; st.split_x = 0.5f;
        while (gdemo_window_poll(win, &st)) {
            @autoreleasepool {
                if (st.trigger_jump) {
                    jumped = !jumped;
                    sc = ginrc_scene_make(jumped);
                }
                gi_cache_render_frame(&gi, &sc, w, h, frame, gi_hdr);
                (void)nrc_render_frame(&nrc, &sc, w, h, frame, 512u, nrc_hdr);
                frame++;

                ginrc_tonemap_reinhard_u8(gi_hdr, w, h, gi_u8);
                for (size_t i = 0u; i < (size_t)w * h; ++i) {
                    rgba[4*i+0] = gi_u8[3*i+0]; rgba[4*i+1] = gi_u8[3*i+1]; rgba[4*i+2] = gi_u8[3*i+2]; rgba[4*i+3] = 255;
                }
                [tGi replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:rgba bytesPerRow:w * 4u];

                ginrc_tonemap_reinhard_u8(nrc_hdr, w, h, nrc_u8);
                for (size_t i = 0u; i < (size_t)w * h; ++i) {
                    rgba[4*i+0] = nrc_u8[3*i+0]; rgba[4*i+1] = nrc_u8[3*i+1]; rgba[4*i+2] = nrc_u8[3*i+2]; rgba[4*i+3] = 255;
                }
                [tNrc replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:rgba bytesPerRow:w * 4u];

                id<CAMetalDrawable> drw = [layer nextDrawable];
                if (!drw || !pso) continue;
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
                rp.colorAttachments[0].texture = drw.texture;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                float mode_f = st.split_view ? 2.0f : (float)st.mode;
                float cfg[4] = { mode_f, st.split_x, 0.0f, 0.0f };
                [enc setRenderPipelineState:pso];
                [enc setFragmentTexture:tGi atIndex:0];
                [enc setFragmentTexture:tNrc atIndex:1];
                [enc setFragmentBytes:cfg length:sizeof(cfg) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                [enc endEncoding];
                [cb presentDrawable:drw];
                [cb commit];
            }
        }
        free(gi_hdr); free(nrc_hdr); free(gi_u8); free(nrc_u8); free(rgba);
        gi_cache_free(&gi); nrc_model_free(&nrc);
        gdemo_window_destroy(win);
        return true;
    }
}
