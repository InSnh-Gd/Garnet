/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m5_render_live.mm - Live RX 9060 XT E2E test for pure-native
 * M5 MTLTexture, IOSurface-backed MTLTexture, texture views, sampler/depth-
 * stencil states, MTLRenderPipelineState (AIR -> NIR -> ACO GFX12),
 * MTLRenderCommandEncoder clear + VS/FS triangle draw, texture<->buffer and
 * texture<->texture blits, presentDrawable: smoke, and fail-closed checks.
 *
 * Build on macOS:
 *   clang++ -arch x86_64 -mmacosx-version-min=12.0 -std=c++20 -fobjc-arc -O2 \
 *     -Wall -Wextra -framework Foundation -framework Metal -framework IOSurface -framework QuartzCore \
 *     src/garnet-metal/tests/test_native_m5_render_live.mm -o gm_native_m5_render_live
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <vector>

@interface NSObject (GarnetM5RenderProbe)
+ (nullable id)createDefaultDeviceWithError:(NSError **)error;
- (BOOL)isReady;
- (NSString *)name;
- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily;
- (uint64_t)unsupportedSelectorCalls;
- (nullable id)newCommandQueue;
- (nullable id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (nullable id)newLibraryWithFile:(NSString *)filepath error:(NSError **)error;
- (nullable id)newFunctionWithName:(NSString *)name;
- (nullable id)newTextureWithDescriptor:(id)desc;
- (nullable id)newTextureWithDescriptor:(id)desc iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane;
- (nullable id)newSamplerStateWithDescriptor:(id)desc;
- (nullable id)newDepthStencilStateWithDescriptor:(id)desc;
- (nullable id)newRenderPipelineStateWithDescriptor:(id)desc error:(NSError **)error;
- (nullable id)newDrawableWithIOSurface:(IOSurfaceRef)iosurface descriptor:(id)desc layer:(nullable id)layer;
- (nullable id)newHeapWithDescriptor:(id)desc;
- (nullable id)newEvent;
- (nullable id)newSharedEvent;
- (nullable id)newIndirectCommandBufferWithDescriptor:(id)desc maxCommandCount:(NSUInteger)maxCount options:(NSUInteger)options;
- (nullable id)newAccelerationStructureWithDescriptor:(id)desc;
- (nullable id)newLibraryWithSource:(NSString *)source options:(nullable id)options error:(NSError **)error;
- (nullable id)commandBuffer;
- (nullable id)blitCommandEncoder;
- (nullable id)renderCommandEncoderWithDescriptor:(id)desc;
- (void)setRenderPipelineState:(id)pso;
- (void)setDepthStencilState:(id)ds;
- (void)setCullMode:(MTLCullMode)cull;
- (void)setFrontFacingWinding:(MTLWinding)winding;
- (void)setViewport:(MTLViewport)vp;
- (void)setScissorRect:(MTLScissorRect)sc;
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count;
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)sSlice sourceLevel:(NSUInteger)sLevel
           sourceOrigin:(MTLOrigin)sOrigin sourceSize:(MTLSize)size
               toBuffer:(id)dst destinationOffset:(NSUInteger)dOff
 destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi;
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)sSlice sourceLevel:(NSUInteger)sLevel
           sourceOrigin:(MTLOrigin)sOrigin sourceSize:(MTLSize)size
              toTexture:(id)dst destinationSlice:(NSUInteger)dSlice
       destinationLevel:(NSUInteger)dLevel destinationOrigin:(MTLOrigin)dOrigin;
- (void)endEncoding;
- (void)presentDrawable:(id)drawable;
- (void)commit;
- (void)waitUntilCompleted;
- (MTLCommandBufferStatus)status;
- (nullable NSError *)error;
- (void)addPresentedHandler:(void (^)(id))block;
- (BOOL)isPresented;
- (id)texture;
- (nullable id)newTextureViewWithPixelFormat:(MTLPixelFormat)fmt;
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr;
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level;
- (void *)contents;
- (NSUInteger)bufferBytesPerRow;
@end

static int fail(const char *msg) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    return 1;
}

static IOSurfaceRef create_bgra_iosurface(uint32_t w, uint32_t h) {
    const uint32_t bpr = ((w * 4u) + 255u) & ~255u;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth : @(w),
        (id)kIOSurfaceHeight : @(h),
        (id)kIOSurfaceBytesPerElement : @(4),
        (id)kIOSurfaceBytesPerRow : @(bpr),
        (id)kIOSurfacePixelFormat : @(kCVPixelFormatType_32BGRA),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 3) {
            std::fprintf(stderr, "usage: %s <GarnetMetal_dylib> <test_m5_render.metallib>\n", argv[0]);
            return 2;
        }
        void *handle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            std::fprintf(stderr, "FAIL: dlopen: %s\n", dlerror());
            return 1;
        }
        Class devCls = NSClassFromString(@"GarnetDevice");
        if (!devCls) return fail("GarnetDevice class missing");

        NSError *err = nil;
        id dev = [devCls createDefaultDeviceWithError:&err];
        if (!dev || ![dev isReady]) {
            std::fprintf(stderr, "FAIL: createDefaultDeviceWithError: %s\n",
                         err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        std::printf("DEVICE name=\"%s\" supportsMetal3=%d\n",
                    [dev name].UTF8String, [dev supportsFamily:MTLGPUFamilyMetal3] ? 1 : 0);
        if ([dev supportsFamily:MTLGPUFamilyMetal3]) return fail("supportsFamily must stay honest NO");

        id queue = [dev newCommandQueue];
        if (!queue) return fail("newCommandQueue failed");

        /* 1. Texture creation (Shared, Private, 3D, Cube, View, CPU replaceRegion/getBytes). */
        constexpr uint32_t kW = 64u, kH = 64u;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:kW
                                                                                     height:kH
                                                                                  mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
        id tex = [dev newTextureWithDescriptor:td];
        if (!tex) return fail("newTextureWithDescriptor(Shared 2D) failed");

        id view = [tex newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
        if (!view) return fail("newTextureViewWithPixelFormat(sRGB) failed");

        std::vector<uint32_t> pattern(kW * kH, 0xFF112233u);
        for (uint32_t i = 0; i < kW * kH; ++i) pattern[i] = 0xFF000000u | (i * 2654435761u & 0x00FFFFFFu);
        std::vector<uint32_t> readCpu(kW * kH, 0u);
        [tex replaceRegion:MTLRegionMake2D(0, 0, kW, kH) mipmapLevel:0 withBytes:pattern.data() bytesPerRow:kW * 4u];
        [tex getBytes:readCpu.data() bytesPerRow:kW * 4u fromRegion:MTLRegionMake2D(0, 0, kW, kH) mipmapLevel:0];
        if (pattern != readCpu) return fail("CPU replaceRegion/getBytes mismatch");
        std::printf("TEX_CPU_ROUNDTRIP ok (%ux%u)\n", kW, kH);

        MTLTextureDescriptor *tdPriv = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        tdPriv.storageMode = MTLStorageModePrivate;
        id texPriv = [dev newTextureWithDescriptor:tdPriv];
        if (!texPriv) return fail("newTextureWithDescriptor(Private) failed");

        MTLTextureDescriptor *tdCube = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:32 mipmapped:NO];
        id texCube = [dev newTextureWithDescriptor:tdCube];
        if (!texCube) return fail("newTextureWithDescriptor(Cube) failed");

        MTLTextureDescriptor *td3D = [[MTLTextureDescriptor alloc] init];
        td3D.textureType = MTLTextureType3D;
        td3D.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td3D.width = 16; td3D.height = 16; td3D.depth = 8;
        id tex3D = [dev newTextureWithDescriptor:td3D];
        if (!tex3D) return fail("newTextureWithDescriptor(3D) failed");
        std::printf("TEX_TYPES ok (Shared, Private, Cube, 3D, sRGB view)\n");

        /* 2. Sampler & DepthStencil states */
        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        id samp = [dev newSamplerStateWithDescriptor:sd];
        if (!samp) return fail("newSamplerStateWithDescriptor failed");

        MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id dsState = [dev newDepthStencilStateWithDescriptor:dsd];
        if (!dsState) return fail("newDepthStencilStateWithDescriptor failed");
        std::printf("SAMPLER_AND_DS ok\n");

        /* 3. Clear render pass -> texture -> buffer SDMA blit readback (exact pixel check). */
        MTLRenderPassDescriptor *clearPass = [MTLRenderPassDescriptor renderPassDescriptor];
        clearPass.colorAttachments[0].texture = tex;
        clearPass.colorAttachments[0].loadAction = MTLLoadActionClear;
        clearPass.colorAttachments[0].storeAction = MTLStoreActionStore;
        clearPass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.5, 1.0, 1.0); /* BGRA: (255, 128, 0, 255) */

        id readBuf = [dev newBufferWithLength:kW * kH * 4u options:MTLResourceStorageModeShared];
        if (!readBuf) return fail("readback buffer alloc failed");
        std::memset([(id<MTLBuffer>)readBuf contents], 0, kW * kH * 4u);

        id cbClear = [queue commandBuffer];
        id rEncClear = [cbClear renderCommandEncoderWithDescriptor:clearPass];
        if (!rEncClear) return fail("renderCommandEncoderWithDescriptor(clear) failed");
        [rEncClear endEncoding];
        id bEncClear = [cbClear blitCommandEncoder];
        [bEncClear copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                        sourceSize:MTLSizeMake(kW, kH, 1) toBuffer:readBuf destinationOffset:0
            destinationBytesPerRow:kW * 4u destinationBytesPerImage:0];
        [bEncClear endEncoding];
        [cbClear commit];
        [cbClear waitUntilCompleted];
        if ([(id<MTLCommandBuffer>)cbClear status] != MTLCommandBufferStatusCompleted) {
            std::fprintf(stderr, "FAIL: cbClear error: %s\n", [cbClear error].localizedDescription.UTF8String);
            return 1;
        }
        const uint8_t *pxClear = static_cast<const uint8_t *>([(id<MTLBuffer>)readBuf contents]);
        uint32_t clearMis = 0u;
        for (uint32_t i = 0; i < kW * kH; ++i) {
            const uint8_t *p = pxClear + i * 4u;
            if (p[0] != 255u || p[1] != 128u || p[2] != 0u || p[3] != 255u) {
                ++clearMis;
            }
        }
        if (clearMis != 0u) {
            std::fprintf(stderr, "FAIL: clear pixel mismatches=%u sample=(%u,%u,%u,%u)\n",
                         clearMis, pxClear[0], pxClear[1], pxClear[2], pxClear[3]);
            return 1;
        }
        std::printf("CLEAR_AND_TEX2BUF_BLIT ok mismatches=0 sample=(%u,%u,%u,%u)\n",
                    pxClear[0], pxClear[1], pxClear[2], pxClear[3]);

        /* 4. Compile VS+FS render pipeline via NativeMetal-AMD (AIR->NIR->ACO GFX12) and draw triangle. */
        err = nil;
        id lib = [dev newLibraryWithFile:[NSString stringWithUTF8String:argv[2]] error:&err];
        if (!lib) {
            std::fprintf(stderr, "FAIL: newLibraryWithFile: %s\n",
                         err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        id vsFn = [lib newFunctionWithName:@"tri_vs"];
        id fsFn = [lib newFunctionWithName:@"tri_fs"];
        if (!vsFn || !fsFn) return fail("missing tri_vs / tri_fs in render metallib");

        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = vsFn;
        rpd.fragmentFunction = fsFn;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;

        err = nil;
        id rps = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!rps) {
            std::fprintf(stderr, "FAIL: newRenderPipelineStateWithDescriptor: %s\n",
                         err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        std::printf("RENDER_PSO_COMPILE ok\n");

        /* Draw fullscreen-covering red triangle (R=1,G=0,B=0,A=1 => BGRA 0,0,255,255) over blue clear. */
        IOSurfaceRef ios = create_bgra_iosurface(kW, kH);
        if (!ios) return fail("IOSurfaceCreate failed");
        id drawable = [dev newDrawableWithIOSurface:ios descriptor:td layer:nil];
        if (!drawable) {
            CFRelease(ios);
            return fail("newDrawableWithIOSurface failed");
        }
        id iosTex = [drawable texture];

        MTLRenderPassDescriptor *drawPass = [MTLRenderPassDescriptor renderPassDescriptor];
        drawPass.colorAttachments[0].texture = iosTex;
        drawPass.colorAttachments[0].loadAction = MTLLoadActionClear;
        drawPass.colorAttachments[0].storeAction = MTLStoreActionStore;
        drawPass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0); /* BGRA: 255,0,0,255 */

        std::shared_ptr<std::atomic<int>> presentedFired = std::make_shared<std::atomic<int>>(0);
        [drawable addPresentedHandler:^(id d) {
            if ([d isPresented]) presentedFired->fetch_add(1, std::memory_order_release);
        }];

        id cbDraw = [queue commandBuffer];
        id rEnc = [cbDraw renderCommandEncoderWithDescriptor:drawPass];
        if (!rEnc) {
            CFRelease(ios);
            return fail("renderCommandEncoderWithDescriptor(draw) failed");
        }
        [rEnc setRenderPipelineState:rps];
        [rEnc setCullMode:MTLCullModeNone];
        [rEnc setFrontFacingWinding:MTLWindingCounterClockwise];
        [rEnc setViewport:(MTLViewport){0, 0, kW, kH, 0, 1}];
        [rEnc setScissorRect:(MTLScissorRect){0, 0, kW, kH}];
        [rEnc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [rEnc endEncoding];

        id texDst = [dev newTextureWithDescriptor:td];
        id bEncT2T = [cbDraw blitCommandEncoder];
        [bEncT2T copyFromTexture:iosTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(kW, kH, 1) toTexture:texDst destinationSlice:0
                destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bEncT2T copyFromTexture:texDst sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(kW, kH, 1) toBuffer:readBuf destinationOffset:0
          destinationBytesPerRow:kW * 4u destinationBytesPerImage:0];
        [bEncT2T endEncoding];

        [cbDraw presentDrawable:drawable];
        [cbDraw commit];
        [cbDraw waitUntilCompleted];
        if ([(id<MTLCommandBuffer>)cbDraw status] != MTLCommandBufferStatusCompleted) {
            std::fprintf(stderr, "FAIL: cbDraw error: %s\n", [cbDraw error].localizedDescription.UTF8String);
            CFRelease(ios);
            return 1;
        }
        if (presentedFired->load(std::memory_order_acquire) != 1 || ![drawable isPresented]) {
            CFRelease(ios);
            return fail("presentDrawable handler did not fire");
        }

        const uint8_t *pxDraw = static_cast<const uint8_t *>([(id<MTLBuffer>)readBuf contents]);
        const uint8_t *center = pxDraw + ((kH / 2u) * kW + (kW / 2u)) * 4u;
        const uint8_t *corner = pxDraw + 0u;
        std::printf("RENDER_TRI_RESULT center_BGRA=(%u,%u,%u,%u) corner_BGRA=(%u,%u,%u,%u)\n",
                    center[0], center[1], center[2], center[3],
                    corner[0], corner[1], corner[2], corner[3]);

        /* Verify IOSurface host bytes match rendered center pixel. */
        IOSurfaceLock(ios, kIOSurfaceLockReadOnly, nullptr);
        const uint32_t iosBpr = static_cast<uint32_t>(IOSurfaceGetBytesPerRow(ios));
        const uint8_t *iosBase = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(ios));
        const uint8_t *iosCenter = iosBase + (kH / 2u) * iosBpr + (kW / 2u) * 4u;
        const bool iosMatches = (std::memcmp(iosCenter, center, 4u) == 0);
        IOSurfaceUnlock(ios, kIOSurfaceLockReadOnly, nullptr);
        CFRelease(ios);

        if (!iosMatches) return fail("IOSurface host bytes mismatch rendered buffer");
        if (center[2] < 240u || center[0] > 15u || center[1] > 15u) {
            return fail("center pixel is not red from triangle FS");
        }
        std::printf("IOSURFACE_AND_PRESENT ok\n");

        /* 5. Fail-closed negative checks (remaining unimplemented selectors) */
        const uint64_t unsup0 = [dev unsupportedSelectorCalls];
        id icb = [dev newIndirectCommandBufferWithDescriptor:(id)[NSObject new] maxCommandCount:1 options:0];
        id as = [dev newAccelerationStructureWithDescriptor:(id)[NSObject new]];
        const uint64_t unsup1 = [dev unsupportedSelectorCalls];
        if (icb || as || (unsup1 - unsup0) != 2ull) {
            return fail("still-unsupported selectors must fail closed");
        }
        /* Implemented runtime MSL compiler must fail closed on invalid syntax. */
        NSError *srcErr = nil;
        id badSrcLib = [dev newLibraryWithSource:@"kernel void broken( {" options:nil error:&srcErr];
        if (badSrcLib || !srcErr) {
            return fail("invalid MSL source must fail closed with non-nil NSError");
        }
        if ([dev newTextureWithDescriptor:(id)[NSObject new]] != nil) {
            return fail("invalid texture descriptor must return nil");
        }
        std::printf("NEGATIVE_CHECKS ok\n");
        std::printf("M5_RENDER_LIVE_RESULT status=PASS\n");
        return 0;
    }
}
