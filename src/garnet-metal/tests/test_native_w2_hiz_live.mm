/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_w2_hiz_live.mm - Live RX 9060 XT verification for Wave 2 GFX12 HiZ FULL_REZ:
 *   1. Reverse-Z (clear=0.0, GREATER) near/far/closer correctness
 *   2. Standard-Z (clear=1.0, LESS) immediately reusing the same Depth32Float HiZ texture
 *   3. Depth-only pre-pass (nil FS) + depth-sampling readback verification
 *   4. Z+S (Depth32Float_Stencil8) FULL_REZ invalidation + stencil test + subsequent Z-only pass
 *   5. High-overdraw occlusion benchmark (1920x1080, opaque occluder + 64 occluded expensive FS quads)
 *      comparing HiZ-ON vs GARNET_NATIVE_HIZ=0 kill-switch.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <vector>

@interface NSObject (GarnetW2HiZProbe)
+ (nullable id)createDefaultDeviceWithError:(NSError **)error;
- (BOOL)isReady;
- (NSString *)name;
- (nullable id)newCommandQueue;
- (nullable id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (nullable id)newLibraryWithFile:(NSString *)filepath error:(NSError **)error;
- (nullable id)newFunctionWithName:(NSString *)name;
- (nullable id)newTextureWithDescriptor:(id)desc;
- (nullable id)newSamplerStateWithDescriptor:(id)desc;
- (nullable id)newDepthStencilStateWithDescriptor:(id)desc;
- (nullable id)newRenderPipelineStateWithDescriptor:(id)desc error:(NSError **)error;
- (nullable id)commandBuffer;
- (nullable id)blitCommandEncoder;
- (nullable id)renderCommandEncoderWithDescriptor:(id)desc;
- (void)setRenderPipelineState:(id)pso;
- (void)setDepthStencilState:(id)ds;
- (void)setStencilReferenceValue:(uint32_t)ref;
- (void)setCullMode:(MTLCullMode)cull;
- (void)setFrontFacingWinding:(MTLWinding)winding;
- (void)setViewport:(MTLViewport)vp;
- (void)setScissorRect:(MTLScissorRect)sc;
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)setFragmentTexture:(nullable id)tex atIndex:(NSUInteger)idx;
- (void)setFragmentSamplerState:(nullable id)samp atIndex:(NSUInteger)idx;
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count;
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)sSlice sourceLevel:(NSUInteger)sLevel
           sourceOrigin:(MTLOrigin)sOrigin sourceSize:(MTLSize)size
               toBuffer:(id)dst destinationOffset:(NSUInteger)dOff
 destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi;
- (void)endEncoding;
- (void)commit;
- (void)waitUntilCompleted;
- (MTLCommandBufferStatus)status;
- (nullable NSError *)error;
- (void *)contents;
@end

static int fail(const char *msg) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    return 1;
}

static bool wait_ok(id cb, const char *tag) {
    [cb commit];
    [cb waitUntilCompleted];
    if ([(id<MTLCommandBuffer>)cb status] != MTLCommandBufferStatusCompleted) {
        NSError *err = [cb error];
        std::fprintf(stderr, "FAIL: %s status=%lu err=%s\n", tag,
                     (unsigned long)[(id<MTLCommandBuffer>)cb status],
                     err ? err.localizedDescription.UTF8String : "(nil)");
        return false;
    }
    return true;
}

static bool readback_bgra(id queue, id dev, id tex, uint32_t w, uint32_t h, std::vector<uint8_t> &out) {
    const uint32_t bytes = w * h * 4u;
    out.assign(bytes, 0u);
    id rb = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (!rb) return false;
    std::memset([rb contents], 0, bytes);
    id cb = [queue commandBuffer];
    id benc = [cb blitCommandEncoder];
    [benc copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1) toBuffer:rb destinationOffset:0
   destinationBytesPerRow:w * 4u destinationBytesPerImage:0];
    [benc endEncoding];
    if (!wait_ok(cb, "readback_bgra")) return false;
    std::memcpy(out.data(), [rb contents], bytes);
    return true;
}

static bool expect_bgra(const std::vector<uint8_t> &px, uint32_t w, uint32_t x, uint32_t y,
                        uint8_t eb, uint8_t eg, uint8_t er, uint8_t ea, int tol, const char *tag) {
    const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
    const int db = std::abs(int(px[off + 0]) - int(eb));
    const int dg = std::abs(int(px[off + 1]) - int(eg));
    const int dr = std::abs(int(px[off + 2]) - int(er));
    const int da = std::abs(int(px[off + 3]) - int(ea));
    if (db > tol || dg > tol || dr > tol || da > tol) {
        std::fprintf(stderr, "FAIL: %s at (%u,%u) got BGRA=(%u,%u,%u,%u) want (%u,%u,%u,%u)\n",
                     tag, x, y, px[off + 0], px[off + 1], px[off + 2], px[off + 3], eb, eg, er, ea);
        return false;
    }
    return true;
}

struct QuadParams {
    float cx, cy, half_w, half_h;
    float z, pad0, pad1, pad2;
};

struct ColorParams {
    float r, g, b, a;
};

int main(int argc, char **argv) {
    @autoreleasepool {
        bool benchOnly = false;
        const char *bundlePath = std::getenv("GARNET_NATIVE_BUNDLE");
        const char *metallibPath = std::getenv("GARNET_HIZ_METALLIB");
        for (int i = 1; i < argc; ++i) {
            if (std::strcmp(argv[i], "--bench-only") == 0) benchOnly = true;
            else if (std::strncmp(argv[i], "--bundle=", 9) == 0) bundlePath = argv[i] + 9;
            else if (std::strncmp(argv[i], "--metallib=", 11) == 0) metallibPath = argv[i] + 11;
        }
        if (!bundlePath || !bundlePath[0]) {
            bundlePath = "../out/GarnetMetal.bundle/Contents/MacOS/GarnetMetal";
        }
        if (!metallibPath || !metallibPath[0]) {
            metallibPath = "hiz_shaders.metallib";
        }

        const char *hizEnv = std::getenv("GARNET_NATIVE_HIZ");
        const bool hizOn = !(hizEnv && hizEnv[0] == '0' && hizEnv[1] == '\0');
        std::printf("[w2-hiz-live] GARNET_NATIVE_HIZ=%s (effective=%s)\n",
                    hizEnv ? hizEnv : "<unset>", hizOn ? "ON" : "OFF");

        void *h = dlopen(bundlePath, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            std::fprintf(stderr, "dlopen failed: %s\n", dlerror());
            return 1;
        }
        Class devCls = NSClassFromString(@"GarnetDevice");
        if (!devCls) return fail("GarnetDevice class not found");
        NSError *err = nil;
        id dev = [devCls createDefaultDeviceWithError:&err];
        if (!dev || ![dev isReady]) {
            std::fprintf(stderr, "device failed: %s\n", err ? err.localizedDescription.UTF8String : "(nil)");
            return 1;
        }
        id queue = [dev newCommandQueue];
        if (!queue) return fail("newCommandQueue failed");
        id lib = [dev newLibraryWithFile:[NSString stringWithUTF8String:metallibPath] error:&err];
        if (!lib) {
            std::fprintf(stderr, "newLibraryWithFile failed: %s\n", err ? err.localizedDescription.UTF8String : "(nil)");
            return 1;
        }
        id vsQuad = [lib newFunctionWithName:@"vs_quad"];
        id fsSolid = [lib newFunctionWithName:@"fs_solid"];
        id fsHeavy = [lib newFunctionWithName:@"fs_heavy"];
        id fsSampleDepth = [lib newFunctionWithName:@"fs_sample_depth"];
        if (!vsQuad || !fsSolid || !fsHeavy || !fsSampleDepth) return fail("missing shader entry points");

        auto makePSO = [&](id fs, MTLPixelFormat colorFmt, MTLPixelFormat depthFmt,
                           MTLPixelFormat stencilFmt, NSError **outErr) -> id {
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = vsQuad;
            rpd.fragmentFunction = fs;
            if (colorFmt != MTLPixelFormatInvalid)
                rpd.colorAttachments[0].pixelFormat = colorFmt;
            rpd.depthAttachmentPixelFormat = depthFmt;
            rpd.stencilAttachmentPixelFormat = stencilFmt;
            return [dev newRenderPipelineStateWithDescriptor:rpd error:outErr];
        };

        auto makeDS = [&](MTLCompareFunction zcmp, BOOL zwrite, BOOL sen,
                          MTLCompareFunction scmp, MTLStencilOperation spass) -> id {
            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = zcmp;
            dsd.depthWriteEnabled = zwrite;
            if (sen) {
                MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
                sd.stencilCompareFunction = scmp;
                sd.stencilFailureOperation = MTLStencilOperationKeep;
                sd.depthFailureOperation = MTLStencilOperationKeep;
                sd.depthStencilPassOperation = spass;
                sd.readMask = 0xFF;
                sd.writeMask = 0xFF;
                dsd.frontFaceStencil = sd;
                dsd.backFaceStencil = sd;
            }
            return [dev newDepthStencilStateWithDescriptor:dsd];
        };

        auto makeTex = [&](MTLPixelFormat fmt, uint32_t w, uint32_t h, MTLStorageMode sm, MTLTextureUsage usage) -> id {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
            td.storageMode = sm;
            td.usage = usage;
            return [dev newTextureWithDescriptor:td];
        };

        if (!benchOnly) {
            const uint32_t W = 256u, H = 256u;
            id colorTex = makeTex(MTLPixelFormatBGRA8Unorm, W, H, MTLStorageModeShared,
                                  MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id depthTex = makeTex(MTLPixelFormatDepth32Float, W, H, MTLStorageModePrivate,
                                  MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            if (!colorTex || !depthTex) return fail("alloc W=256 color/depth failed");

            id psoCD = makePSO(fsSolid, MTLPixelFormatBGRA8Unorm, MTLPixelFormatDepth32Float, MTLPixelFormatInvalid, &err);
            id psoZOnly = makePSO(nil, MTLPixelFormatInvalid, MTLPixelFormatDepth32Float, MTLPixelFormatInvalid, &err);
            id psoSample = makePSO(fsSampleDepth, MTLPixelFormatBGRA8Unorm, MTLPixelFormatInvalid, MTLPixelFormatInvalid, &err);
            if (!psoCD || !psoZOnly || !psoSample) return fail("PSO creation failed");

            id dsRevZ = makeDS(MTLCompareFunctionGreater, YES, NO, MTLCompareFunctionAlways, MTLStencilOperationKeep);
            id dsStdZ = makeDS(MTLCompareFunctionLess, YES, NO, MTLCompareFunctionAlways, MTLStencilOperationKeep);

            /* 1. Reverse-Z (clear=0.0, GREATER):
             *    - Draw 1: full screen z=0.8 GREEN (passes over 0.0)
             *    - Draw 2: full screen z=0.3 RED (MUST be rejected by HiZ/Z!)
             *    - Draw 3: center half z=0.95 BLUE (MUST pass over 0.8) */
            {
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = colorTex;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                rpd.depthAttachment.texture = depthTex;
                rpd.depthAttachment.loadAction = MTLLoadActionClear;
                rpd.depthAttachment.storeAction = MTLStoreActionStore;
                rpd.depthAttachment.clearDepth = 0.0;

                id cb = [queue commandBuffer];
                id enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setViewport:(MTLViewport){0, 0, (double)W, (double)H, 0.0, 1.0}];
                [enc setScissorRect:(MTLScissorRect){0, 0, W, H}];
                [enc setCullMode:MTLCullModeNone];
                [enc setRenderPipelineState:psoCD];
                [enc setDepthStencilState:dsRevZ];

                QuadParams q1 = {0, 0, 1.0f, 1.0f, 0.8f, 0, 0, 0}; ColorParams c1 = {0, 1, 0, 1};
                [enc setVertexBytes:&q1 length:sizeof(q1) atIndex:0];
                [enc setFragmentBytes:&c1 length:sizeof(c1) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                QuadParams q2 = {0, 0, 1.0f, 1.0f, 0.3f, 0, 0, 0}; ColorParams c2 = {1, 0, 0, 1};
                [enc setVertexBytes:&q2 length:sizeof(q2) atIndex:0];
                [enc setFragmentBytes:&c2 length:sizeof(c2) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                QuadParams q3 = {0, 0, 0.4f, 0.4f, 0.95f, 0, 0, 0}; ColorParams c3 = {0, 0, 1, 1};
                [enc setVertexBytes:&q3 length:sizeof(q3) atIndex:0];
                [enc setFragmentBytes:&c3 length:sizeof(c3) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                [enc endEncoding];
                if (!wait_ok(cb, "reverse-z")) return 1;

                std::vector<uint8_t> px;
                if (!readback_bgra(queue, dev, colorTex, W, H, px)) return 1;
                if (!expect_bgra(px, W, 16, 16, 0, 255, 0, 255, 2, "reverse-z outer green")) return 1;
                if (!expect_bgra(px, W, 128, 128, 255, 0, 0, 255, 2, "reverse-z center blue")) return 1;
                std::printf("PASS: [1] Reverse-Z (clear=0.0, GREATER)\n");
            }

            /* 2. Standard-Z reusing SAME depthTex (clear=1.0, LESS). */
            {
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = colorTex;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                rpd.depthAttachment.texture = depthTex;
                rpd.depthAttachment.loadAction = MTLLoadActionClear;
                rpd.depthAttachment.storeAction = MTLStoreActionStore;
                rpd.depthAttachment.clearDepth = 1.0;

                id cb = [queue commandBuffer];
                id enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setViewport:(MTLViewport){0, 0, (double)W, (double)H, 0.0, 1.0}];
                [enc setScissorRect:(MTLScissorRect){0, 0, W, H}];
                [enc setCullMode:MTLCullModeNone];
                [enc setRenderPipelineState:psoCD];
                [enc setDepthStencilState:dsStdZ];

                QuadParams q1 = {0, 0, 1.0f, 1.0f, 0.2f, 0, 0, 0}; ColorParams c1 = {0, 1, 0, 1};
                [enc setVertexBytes:&q1 length:sizeof(q1) atIndex:0];
                [enc setFragmentBytes:&c1 length:sizeof(c1) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                QuadParams q2 = {0, 0, 1.0f, 1.0f, 0.7f, 0, 0, 0}; ColorParams c2 = {1, 0, 0, 1};
                [enc setVertexBytes:&q2 length:sizeof(q2) atIndex:0];
                [enc setFragmentBytes:&c2 length:sizeof(c2) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                QuadParams q3 = {0, 0, 0.4f, 0.4f, 0.1f, 0, 0, 0}; ColorParams c3 = {0, 0, 1, 1};
                [enc setVertexBytes:&q3 length:sizeof(q3) atIndex:0];
                [enc setFragmentBytes:&c3 length:sizeof(c3) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                [enc endEncoding];
                if (!wait_ok(cb, "standard-z-reuse")) return 1;

                std::vector<uint8_t> px;
                if (!readback_bgra(queue, dev, colorTex, W, H, px)) return 1;
                if (!expect_bgra(px, W, 16, 16, 0, 255, 0, 255, 2, "std-z outer green")) return 1;
                if (!expect_bgra(px, W, 128, 128, 255, 0, 0, 255, 2, "std-z center blue")) return 1;
                std::printf("PASS: [2] Standard-Z reuse on same HiZ depth texture\n");
            }

            /* 3. Depth-only pre-pass (z=0.5) + depth sampling pass. */
            {
                MTLRenderPassDescriptor *zpd = [MTLRenderPassDescriptor renderPassDescriptor];
                zpd.depthAttachment.texture = depthTex;
                zpd.depthAttachment.loadAction = MTLLoadActionClear;
                zpd.depthAttachment.storeAction = MTLStoreActionStore;
                zpd.depthAttachment.clearDepth = 1.0;

                id cb = [queue commandBuffer];
                id zenc = [cb renderCommandEncoderWithDescriptor:zpd];
                [zenc setViewport:(MTLViewport){0, 0, (double)W, (double)H, 0.0, 1.0}];
                [zenc setScissorRect:(MTLScissorRect){0, 0, W, H}];
                [zenc setCullMode:MTLCullModeNone];
                [zenc setRenderPipelineState:psoZOnly];
                [zenc setDepthStencilState:dsStdZ];
                QuadParams qz = {0, 0, 1.0f, 1.0f, 0.5f, 0, 0, 0};
                [zenc setVertexBytes:&qz length:sizeof(qz) atIndex:0];
                [zenc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [zenc endEncoding];
                if (!wait_ok(cb, "depth-only")) return 1;

                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.minFilter = MTLSamplerMinMagFilterNearest;
                sd.magFilter = MTLSamplerMinMagFilterNearest;
                id samp = [dev newSamplerStateWithDescriptor:sd];

                MTLRenderPassDescriptor *spd = [MTLRenderPassDescriptor renderPassDescriptor];
                spd.colorAttachments[0].texture = colorTex;
                spd.colorAttachments[0].loadAction = MTLLoadActionClear;
                spd.colorAttachments[0].storeAction = MTLStoreActionStore;
                spd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

                id cb2 = [queue commandBuffer];
                id senc = [cb2 renderCommandEncoderWithDescriptor:spd];
                [senc setViewport:(MTLViewport){0, 0, (double)W, (double)H, 0.0, 1.0}];
                [senc setScissorRect:(MTLScissorRect){0, 0, W, H}];
                [senc setCullMode:MTLCullModeNone];
                [senc setRenderPipelineState:psoSample];
                QuadParams qs = {0, 0, 1.0f, 1.0f, 0.0f, 0, 0, 0};
                [senc setVertexBytes:&qs length:sizeof(qs) atIndex:0];
                [senc setFragmentTexture:depthTex atIndex:0];
                [senc setFragmentSamplerState:samp atIndex:0];
                [senc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [senc endEncoding];
                if (!wait_ok(cb2, "depth-sample")) return 1;

                std::vector<uint8_t> px;
                if (!readback_bgra(queue, dev, colorTex, W, H, px)) return 1;
                if (!expect_bgra(px, W, 128, 128, 128, 128, 128, 255, 4, "depth-sample 0.5")) return 1;
                std::printf("PASS: [3] Depth-only pre-pass + depth sampling (0.5 -> ~128)\n");
            }

            /* 4. Z+S (Depth32Float_Stencil8) FULL_REZ invalidation + stencil pass/reject + Z-only follow-up. */
            {
                id dsTex = makeTex(MTLPixelFormatDepth32Float_Stencil8, W, H, MTLStorageModePrivate,
                                   MTLTextureUsageRenderTarget);
                id psoZS = makePSO(fsSolid, MTLPixelFormatBGRA8Unorm, MTLPixelFormatDepth32Float_Stencil8,
                                   MTLPixelFormatDepth32Float_Stencil8, &err);
                if (!dsTex || !psoZS) return fail("D32FS8 alloc/PSO failed");

                id dsWriteZS = makeDS(MTLCompareFunctionLess, YES, YES,
                                      MTLCompareFunctionAlways, MTLStencilOperationReplace);
                id dsTestEq = makeDS(MTLCompareFunctionLessEqual, NO, YES,
                                     MTLCompareFunctionEqual, MTLStencilOperationKeep);
                id dsZOnlyPass = makeDS(MTLCompareFunctionLess, YES, NO,
                                        MTLCompareFunctionAlways, MTLStencilOperationKeep);

                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = colorTex;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                rpd.depthAttachment.texture = dsTex;
                rpd.depthAttachment.loadAction = MTLLoadActionClear;
                rpd.depthAttachment.storeAction = MTLStoreActionStore;
                rpd.depthAttachment.clearDepth = 1.0;
                rpd.stencilAttachment.texture = dsTex;
                rpd.stencilAttachment.loadAction = MTLLoadActionClear;
                rpd.stencilAttachment.storeAction = MTLStoreActionStore;
                rpd.stencilAttachment.clearStencil = 0;

                id cb = [queue commandBuffer];
                id enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setViewport:(MTLViewport){0, 0, (double)W, (double)H, 0.0, 1.0}];
                [enc setScissorRect:(MTLScissorRect){0, 0, W, H}];
                [enc setCullMode:MTLCullModeNone];
                [enc setRenderPipelineState:psoZS];

                /* Write z=0.5 + stencil=0x55 across center, triggers FULL_REZ WRITE_DATA(0) */
                [enc setDepthStencilState:dsWriteZS];
                [enc setStencilReferenceValue:0x55u];
                QuadParams q1 = {0, 0, 0.5f, 0.5f, 0.5f, 0, 0, 0}; ColorParams c1 = {0, 1, 0, 1};
                [enc setVertexBytes:&q1 length:sizeof(q1) atIndex:0];
                [enc setFragmentBytes:&c1 length:sizeof(c1) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                /* Stencil EQUAL 0xAA -> MUST reject */
                [enc setDepthStencilState:dsTestEq];
                [enc setStencilReferenceValue:0xAAu];
                QuadParams q2 = {0, 0, 1.0f, 1.0f, 0.4f, 0, 0, 0}; ColorParams c2 = {1, 0, 0, 1};
                [enc setVertexBytes:&q2 length:sizeof(q2) atIndex:0];
                [enc setFragmentBytes:&c2 length:sizeof(c2) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                /* Stencil EQUAL 0x55 -> MUST pass (BLUE center) */
                [enc setStencilReferenceValue:0x55u];
                QuadParams q3 = {0, 0, 1.0f, 1.0f, 0.4f, 0, 0, 0}; ColorParams c3 = {0, 0, 1, 1};
                [enc setVertexBytes:&q3 length:sizeof(q3) atIndex:0];
                [enc setFragmentBytes:&c3 length:sizeof(c3) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                /* Z-only draw after Z+S invalidation in SAME pass (COND_EXEC skips!) */
                [enc setDepthStencilState:dsZOnlyPass];
                QuadParams q4 = {0, 0, 0.2f, 0.2f, 0.2f, 0, 0, 0}; ColorParams c4 = {1, 1, 0, 1};
                [enc setVertexBytes:&q4 length:sizeof(q4) atIndex:0];
                [enc setFragmentBytes:&c4 length:sizeof(c4) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                [enc endEncoding];
                if (!wait_ok(cb, "zs-fallback")) return 1;

                std::vector<uint8_t> px;
                if (!readback_bgra(queue, dev, colorTex, W, H, px)) return 1;
                if (!expect_bgra(px, W, 16, 16, 0, 0, 0, 255, 2, "zs outer black")) return 1;
                if (!expect_bgra(px, W, 96, 128, 255, 0, 0, 255, 2, "zs stencil=0x55 blue")) return 1;
                if (!expect_bgra(px, W, 128, 128, 0, 255, 255, 255, 2, "zs post-inval yellow")) return 1;
                std::printf("PASS: [4] Z+S (D32F_S8) FULL_REZ invalidation + COND_EXEC skip + stencil\n");

                /* Follow-up pass on same D32F_S8 triggers SDMA 0xFFFF0000 re-init automatically. */
                MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd2.colorAttachments[0].texture = colorTex;
                rpd2.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd2.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                rpd2.depthAttachment.texture = dsTex;
                rpd2.depthAttachment.loadAction = MTLLoadActionClear;
                rpd2.depthAttachment.storeAction = MTLStoreActionStore;
                rpd2.depthAttachment.clearDepth = 0.0;

                id cb2 = [queue commandBuffer];
                id enc2 = [cb2 renderCommandEncoderWithDescriptor:rpd2];
                [enc2 setViewport:(MTLViewport){0, 0, (double)W, (double)H, 0.0, 1.0}];
                [enc2 setScissorRect:(MTLScissorRect){0, 0, W, H}];
                [enc2 setCullMode:MTLCullModeNone];
                [enc2 setRenderPipelineState:psoZS];
                [enc2 setDepthStencilState:dsRevZ];
                QuadParams qr1 = {0, 0, 1.0f, 1.0f, 0.8f, 0, 0, 0}; ColorParams cr1 = {0, 1, 0, 1};
                [enc2 setVertexBytes:&qr1 length:sizeof(qr1) atIndex:0];
                [enc2 setFragmentBytes:&cr1 length:sizeof(cr1) atIndex:0];
                [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                QuadParams qr2 = {0, 0, 1.0f, 1.0f, 0.2f, 0, 0, 0}; ColorParams cr2 = {1, 0, 0, 1};
                [enc2 setVertexBytes:&qr2 length:sizeof(qr2) atIndex:0];
                [enc2 setFragmentBytes:&cr2 length:sizeof(cr2) atIndex:0];
                [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc2 endEncoding];
                if (!wait_ok(cb2, "zs-reinit-revz")) return 1;
                if (!readback_bgra(queue, dev, colorTex, W, H, px)) return 1;
                if (!expect_bgra(px, W, 128, 128, 0, 255, 0, 255, 2, "zs reinit revz green")) return 1;
                std::printf("PASS: [4b] D32F_S8 HiZ auto re-init via SDMA 0xFFFF0000 after invalidation\n");
            }
        }

        /* 5. High-overdraw occlusion benchmark (1920x1080, 1 near occluder + 64 occluded heavy quads). */
        {
            const uint32_t BW = 1920u, BH = 1080u;
            id cTex = makeTex(MTLPixelFormatBGRA8Unorm, BW, BH, MTLStorageModeShared,
                              MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id dTex = makeTex(MTLPixelFormatDepth32Float, BW, BH, MTLStorageModePrivate,
                              MTLTextureUsageRenderTarget);
            id psoOcc = makePSO(fsSolid, MTLPixelFormatBGRA8Unorm, MTLPixelFormatDepth32Float, MTLPixelFormatInvalid, &err);
            id psoHeavy = makePSO(fsHeavy, MTLPixelFormatBGRA8Unorm, MTLPixelFormatDepth32Float, MTLPixelFormatInvalid, &err);
            if (!cTex || !dTex || !psoOcc || !psoHeavy) return fail("bench setup failed");
            id dsRevZ = makeDS(MTLCompareFunctionGreater, YES, NO, MTLCompareFunctionAlways, MTLStencilOperationKeep);

            auto runOne = [&]() -> bool {
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = cTex;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                rpd.depthAttachment.texture = dTex;
                rpd.depthAttachment.loadAction = MTLLoadActionClear;
                rpd.depthAttachment.storeAction = MTLStoreActionStore;
                rpd.depthAttachment.clearDepth = 0.0;

                id cb = [queue commandBuffer];
                id enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setViewport:(MTLViewport){0, 0, (double)BW, (double)BH, 0.0, 1.0}];
                [enc setScissorRect:(MTLScissorRect){0, 0, BW, BH}];
                [enc setCullMode:MTLCullModeNone];
                [enc setDepthStencilState:dsRevZ];

                /* Near opaque occluder at z=0.9 (GREEN) */
                [enc setRenderPipelineState:psoOcc];
                QuadParams qNear = {0, 0, 1.0f, 1.0f, 0.9f, 0, 0, 0}; ColorParams cNear = {0, 1, 0, 1};
                [enc setVertexBytes:&qNear length:sizeof(qNear) atIndex:0];
                [enc setFragmentBytes:&cNear length:sizeof(cNear) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

                /* 64 occluded full-screen heavy FS quads at z=0.1..0.5 */
                [enc setRenderPipelineState:psoHeavy];
                for (int k = 0; k < 64; ++k) {
                    QuadParams qFar = {0, 0, 1.0f, 1.0f, 0.1f + 0.005f * (float)k, 0, 0, 0};
                    ColorParams cFar = {1, 0, 0, 1};
                    [enc setVertexBytes:&qFar length:sizeof(qFar) atIndex:0];
                    [enc setFragmentBytes:&cFar length:sizeof(cFar) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                }
                [enc endEncoding];
                return wait_ok(cb, "bench-pass");
            };

            /* Warmup */
            for (int w = 0; w < 3; ++w) {
                if (!runOne()) return 1;
            }
            const int iters = 15;
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < iters; ++i) {
                if (!runOne()) return 1;
            }
            const auto t1 = std::chrono::steady_clock::now();
            const double avg_ms = std::chrono::duration<double, std::milli>(t1 - t0).count() / iters;

            std::vector<uint8_t> px;
            if (!readback_bgra(queue, dev, cTex, BW, BH, px)) return 1;
            if (!expect_bgra(px, BW, 960, 540, 0, 255, 0, 255, 2, "bench occluder green")) return 1;
            std::printf("BENCH: [5] 1920x1080 64x-overdraw HiZ=%s avg=%.3f ms/frame (15 iters)\n",
                        hizOn ? "ON" : "OFF", avg_ms);
        }

        std::printf("ALL PASS (%s)\n", hizOn ? "HiZ=ON" : "HiZ=OFF");
        return 0;
    }
}
