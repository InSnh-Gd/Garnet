// test-metal3-swizzle.m: live RDNA 4 / reference Metal verification
// (MTLTextureDescriptor.swizzle, newTextureViewWithPixelFormat:...:swizzle:, composition,
// Zero/One/BGRA/A8/Depth32Float sampling, and illegal swizzle usage refusal).
// Run on macOS with run-metal-test.sh test-metal3-swizzle OUTPUT_DIR -- BUNDLE|--reference.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

@interface NSObject (GarnetTestAccelInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

static id<MTLDevice> createGarnetDevice(Class cls) {
    id<MTLDevice> dev = nil;
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (iokit) {
        typedef void *(*io_matching_fn)(const char *);
        typedef uint32_t (*io_get_svc_fn)(uint32_t, void *);
        typedef int (*io_rel_fn)(uint32_t);
        io_matching_fn matchFn = (io_matching_fn)dlsym(iokit, "IOServiceMatching");
        io_get_svc_fn getSvcFn = (io_get_svc_fn)dlsym(iokit, "IOServiceGetMatchingService");
        io_rel_fn relFn = (io_rel_fn)dlsym(iokit, "IOObjectRelease");
        if (matchFn && getSvcFn) {
            void *matching = matchFn("GarnetAccelerator");
            uint32_t port = matching ? getSvcFn(0u /* kIOMainPortDefault */, matching) : 0u;
            if (port) {
                if ([cls instancesRespondToSelector:@selector(initWithAcceleratorPort:)])
                    dev = [[cls alloc] initWithAcceleratorPort:port];
                if (relFn) relFn(port);
            }
        }
    }
    if (!dev) {
        dev = [[cls alloc] init];
        if (dev && [dev respondsToSelector:sel_registerName("initLimits")])
            ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
    }
    return dev;
}

static void failf(NSString *msg) __attribute__((noreturn));
static void failf(NSString *msg) {
    fprintf(stderr, "METAL3_SWIZZLE_FAIL %s\n", msg.UTF8String);
    _exit(1);
}

static void require(BOOL cond, NSString *msg) {
    if (!cond) failf(msg);
}

static void finish(id<MTLCommandBuffer> cb, NSString *tag) {
    require(cb != nil, [NSString stringWithFormat:@"%@: nil command buffer", tag]);
    [cb commit];
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusCompleted && !cb.error,
            [NSString stringWithFormat:@"%@: status=%lu err=%@", tag, (unsigned long)cb.status, cb.error]);
}

static void sampleTex(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLComputePipelineState> pso,
                      id<MTLTexture> tex, float out[4], NSString *tag) {
    id<MTLBuffer> buf = [dev newBufferWithLength:4 * sizeof(float) options:MTLResourceStorageModeShared];
    require(buf != nil, [NSString stringWithFormat:@"%@: output buffer nil", tag]);
    memset(buf.contents, 0xA5, buf.length);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    require(enc != nil, [NSString stringWithFormat:@"%@: compute encoder nil", tag]);
    [enc setComputePipelineState:pso];
    [enc setTexture:tex atIndex:0];
    [enc setBuffer:buf offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    finish(cb, tag);
    memcpy(out, buf.contents, 4 * sizeof(float));
}

static void checkVec4(const float got[4], const float exp[4], float tol, NSString *tag) {
    for (int i = 0; i < 4; i++) {
        if (!(fabsf(got[i] - exp[i]) <= tol)) {
            failf([NSString stringWithFormat:@"%@: ch %d got %g expected %g (got=[%g,%g,%g,%g] exp=[%g,%g,%g,%g])",
                   tag, i, got[i], exp[i], got[0], got[1], got[2], got[3], exp[0], exp[1], exp[2], exp[3]]);
        }
    }
}

static void checkSwzEq(MTLTextureSwizzleChannels got, MTLTextureSwizzleChannels exp, NSString *tag) {
    require(got.red == exp.red && got.green == exp.green && got.blue == exp.blue && got.alpha == exp.alpha,
            [NSString stringWithFormat:@"%@: swizzle (%u,%u,%u,%u) != expected (%u,%u,%u,%u)",
             tag, (unsigned)got.red, (unsigned)got.green, (unsigned)got.blue, (unsigned)got.alpha,
             (unsigned)exp.red, (unsigned)exp.green, (unsigned)exp.blue, (unsigned)exp.alpha]);
}

static void checkStorageAlpha(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    NSError *err = nil;
    id<MTLComputePipelineState> writer = [dev newComputePipelineStateWithFunction:
        [lib newFunctionWithName:@"write_mask"] error:&err];
    require(writer != nil, [NSString stringWithFormat:@"write_mask pipeline: %@", err]);
    id<MTLComputePipelineState> reader = [dev newComputePipelineStateWithFunction:
        [lib newFunctionWithName:@"read_mask"] error:&err];
    require(reader != nil, [NSString stringWithFormat:@"read_mask pipeline: %@", err]);
    const MTLTextureUsage rw = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    const MTLPixelFormat alpha = MTLPixelFormatA8Unorm, red = MTLPixelFormatR8Unorm;
    const MTLTextureUsage view = MTLTextureUsagePixelFormatView, rt = MTLTextureUsageRenderTarget;
    const struct { MTLPixelFormat base, format; MTLTextureUsage usage; } cases[] = {
        {alpha, alpha, rw}, {alpha, alpha, rw | view}, {alpha, alpha, rw | rt},
        {alpha, alpha, rw | rt | view}, {alpha, alpha, MTLTextureUsageUnknown},
        {red, alpha, rw | view}, {red, red, rw},
    };
    const MTLRegion region = MTLRegionMake2D(0, 0, 4, 1);
    MTLTextureDescriptor *controlDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:red width:4 height:1 mipmapped:NO];
    controlDesc.usage = rw;
    controlDesc.storageMode = MTLStorageModeShared;
    id<MTLTexture> control = [dev newTextureWithDescriptor:controlDesc];
    require(control != nil, @"R8 storage control missing");
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:cases[i].base
            width:4 height:1 mipmapped:NO];
        d.usage = cases[i].usage;
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> base = [dev newTextureWithDescriptor:d];
        id<MTLTexture> tex = cases[i].base == cases[i].format ? base : [base newTextureViewWithPixelFormat:cases[i].format];
        NSString *tag = [NSString stringWithFormat:@"%@ as %@ usage=%lu", cases[i].base == red ? @"R8" : @"A8",
                         cases[i].format == red ? @"R8" : @"A8", (unsigned long)d.usage];
        require(tex != nil, tag);
        uint8_t bytes[4] = {63, 63, 63, 63};
        [base replaceRegion:region mipmapLevel:0 withBytes:bytes bytesPerRow:4];
        [control replaceRegion:region mipmapLevel:0 withBytes:bytes bytesPerRow:4];
        id<MTLBuffer> lanes = [dev newBufferWithLength:16 * sizeof(float) options:MTLResourceStorageModeShared];
        require(lanes != nil, tag);
        memset(lanes.contents, 0xa5, lanes.length);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:writer];
        [enc setTexture:control atIndex:0];
        [enc setTexture:tex atIndex:70];
        [enc dispatchThreads:region.size threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        finish(cb, tag);
        [control getBytes:bytes bytesPerRow:4 fromRegion:region mipmapLevel:0];
        const uint8_t redBytes[4] = {171,171,171,171};
        require(memcmp(bytes, redBytes, 4) == 0, [tag stringByAppendingString:@" R8 control lost red"]);
        [base getBytes:bytes bytesPerRow:4 fromRegion:region mipmapLevel:0];
        const uint8_t *expected = cases[i].format == red ? redBytes : (uint8_t[]){0,0,255,0};
        require(memcmp(bytes, expected, 4) == 0, [NSString stringWithFormat:@"%@ wrote [%u,%u,%u,%u]",
                tag, bytes[0], bytes[1], bytes[2], bytes[3]]);
        cb = [q commandBuffer];
        enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:reader];
        [enc setTexture:tex atIndex:0];
        [enc setBuffer:lanes offset:0 atIndex:0];
        [enc dispatchThreads:region.size threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        finish(cb, tag);
        for (unsigned x = 0; x < 4; x++) {
            float val = expected[x] / 255.f;
            const float rgba[] = {cases[i].format == red ? val : 0, 0, 0, cases[i].format == red ? 1 : val};
            checkVec4((float *)lanes.contents + x * 4, rgba, 0.001f, tag);
        }
        printf("%s bytes=[%u,%u,%u,%u] read lanes PASS\n", tag.UTF8String, bytes[0], bytes[1], bytes[2], bytes[3]);
    }
    puts("METAL3_SWIZZLE_CASE_PASS a8_storage_alpha");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        if (argc != 2) {
            fprintf(stderr, "Usage: %s BUNDLE|--reference\n", argv[0]);
            return 2;
        }
        BOOL reference = strcmp(argv[1], "--reference") == 0;
        id<MTLDevice> dev = nil;
        if (reference) {
            dev = MTLCreateSystemDefaultDevice();
        } else {
            setenv("GARNET_ALLOW", "1", 1);
            NSError *err = nil;
            if (![[NSBundle bundleWithPath:@(argv[1])] loadAndReturnError:&err])
                failf([NSString stringWithFormat:@"bundle load: %@", err]);
            Class cls = objc_getClass("GarnetDevice");
            require(cls != Nil, @"GarnetDevice missing");
            dev = createGarnetDevice(cls);
        }
        require(dev != nil, @"device unavailable");
        id<MTLCommandQueue> q = [dev newCommandQueue];
        require(q != nil, @"command queue unavailable");

        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 cover(uint i [[vertex_id]]) {\n"
             "    return float4(i == 1 ? 3.0 : -1.0, i == 2 ? 3.0 : -1.0, 0, 1); }\n"
             "fragment float4 mask() { return float4(0.1, 0, 0, 0.5); }\n"
             "kernel void write_mask(texture2d<float, access::write> control [[texture(0)]],\n"
             "    texture2d<float, access::write> t [[texture(70)]], uint2 p [[thread_position_in_grid]]) {\n"
             "    float4 value = float4(0.67, 0.1, 0.1, p.x == 2 ? 1.0 : 0.0);\n"
             "    t.write(value, p); control.write(value, p); }\n"
             "kernel void read_mask(texture2d<float, access::read_write> t [[texture(0)]],\n"
             "    device float4 *out [[buffer(0)]], uint2 p [[thread_position_in_grid]]) { out[p.x] = t.read(p); }\n"
             "kernel void sample_rgba(texture2d<float> t [[texture(0)]],\n"
             "                        device float4 *out [[buffer(0)]]) {\n"
             "    constexpr sampler s(filter::nearest);\n"
             "    out[0] = t.sample(s, float2(0.5, 0.5));\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        require(lib != nil, [NSString stringWithFormat:@"library compile: %@", err]);
        id<MTLFunction> fn = [lib newFunctionWithName:@"sample_rgba"];
        require(fn != nil, @"sample_rgba function missing");
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
        require(pso != nil, [NSString stringWithFormat:@"compute pipeline: %@", err]);
        if (!reference) checkStorageAlpha(dev, q, lib);

        const uint8_t rgbaPx[4] = { 51, 102, 153, 204 }; // R=0.2, G=0.4, B=0.6, A=0.8
        const uint8_t bgraPx[4] = { 153, 102, 51, 204 }; // BGRA bytes -> R=0.2, G=0.4, B=0.6, A=0.8
        const float tol = 0.01f;

        // 1. MTLTextureDescriptor.swizzle on RGBA8Unorm (channel swap + Zero/One).
        {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                          width:4 height:4 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            td.storageMode = MTLStorageModeShared;
            MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(
                MTLTextureSwizzleBlue, MTLTextureSwizzleZero, MTLTextureSwizzleOne, MTLTextureSwizzleRed);
            td.swizzle = sw;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            require(tex != nil, @"RGBA8 descriptor swizzle texture nil");
            checkSwzEq(tex.swizzle, sw, @"RGBA8 descriptor swizzle");
            uint8_t img[4 * 4 * 4];
            for (int i = 0; i < 16; i++) memcpy(img + i * 4, rgbaPx, 4);
            [tex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:img bytesPerRow:16];

            float got[4] = {0};
            sampleTex(dev, q, pso, tex, got, @"desc_rgba_b01r");
            const float exp[4] = { 0.6f, 0.0f, 1.0f, 0.2f };
            checkVec4(got, exp, tol, @"desc_rgba_b01r");

            // Underlying bytes must remain untouched by swizzle.
            uint8_t raw[4 * 4 * 4] = {0};
            [tex getBytes:raw bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
            require(memcmp(raw, img, sizeof raw) == 0, @"descriptor swizzle mutated raw texel bytes");

            // Non-swizzle view overload inherits parent swizzle.
            id<MTLTexture> inheritView = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
            require(inheritView != nil, @"inheritView nil");
            checkSwzEq(inheritView.swizzle, sw, @"inheritView swizzle");
            sampleTex(dev, q, pso, inheritView, got, @"inherit_view");
            checkVec4(got, exp, tol, @"inherit_view");
            puts("METAL3_SWIZZLE_CASE_PASS descriptor_and_inherit");
        }

        // 2. Nested swizzle composition (Apple doc example: parent=[R,1,1,G], view=[R,G,A,B] -> [R,1,G,1])
        //    plus BGRA8Unorm double-swap back to identity.
        {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:4 height:4 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            td.storageMode = MTLStorageModeShared;
            MTLTextureSwizzleChannels pSwz = MTLTextureSwizzleChannelsMake(
                MTLTextureSwizzleRed, MTLTextureSwizzleOne, MTLTextureSwizzleOne, MTLTextureSwizzleGreen);
            td.swizzle = pSwz;
            id<MTLTexture> base = [dev newTextureWithDescriptor:td];
            require(base != nil, @"BGRA8 base swizzle texture nil");
            uint8_t img[4 * 4 * 4];
            for (int i = 0; i < 16; i++) memcpy(img + i * 4, bgraPx, 4);
            [base replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:img bytesPerRow:16];

            MTLTextureSwizzleChannels vSwz = MTLTextureSwizzleChannelsMake(
                MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleAlpha, MTLTextureSwizzleBlue);
            MTLTextureSwizzleChannels expectedComposed = MTLTextureSwizzleChannelsMake(
                MTLTextureSwizzleRed, MTLTextureSwizzleOne, MTLTextureSwizzleGreen, MTLTextureSwizzleOne);
            id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                          textureType:MTLTextureType2D
                                                               levels:NSMakeRange(0, 1)
                                                               slices:NSMakeRange(0, 1)
                                                              swizzle:vSwz];
            require(view != nil, @"nested composed view nil");
            checkSwzEq(view.swizzle, expectedComposed, @"Apple doc composed swizzle");
            float got[4] = {0};
            sampleTex(dev, q, pso, view, got, @"composed_apple_example");
            const float exp[4] = { 0.2f, 1.0f, 0.4f, 1.0f };
            checkVec4(got, exp, tol, @"composed_apple_example");

            // Double BGRA swap returns original RGBA channels.
            MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:4 height:4 mipmapped:NO];
            td2.usage = MTLTextureUsageShaderRead;
            td2.storageMode = MTLStorageModeShared;
            MTLTextureSwizzleChannels swapRB = MTLTextureSwizzleChannelsMake(
                MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
            td2.swizzle = swapRB;
            id<MTLTexture> tSwap = [dev newTextureWithDescriptor:td2];
            require(tSwap != nil, @"tSwap nil");
            [tSwap replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:img bytesPerRow:16];
            id<MTLTexture> tUnSwap = [tSwap newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                              textureType:MTLTextureType2D
                                                                   levels:NSMakeRange(0, 1)
                                                                   slices:NSMakeRange(0, 1)
                                                                  swizzle:swapRB];
            require(tUnSwap != nil, @"tUnSwap nil");
            checkSwzEq(tUnSwap.swizzle, MTLTextureSwizzleChannelsDefault, @"double swap -> identity");
            sampleTex(dev, q, pso, tUnSwap, got, @"double_swap_identity");
            const float expOrig[4] = { 0.2f, 0.4f, 0.6f, 0.8f };
            checkVec4(got, expOrig, tol, @"double_swap_identity");
            puts("METAL3_SWIZZLE_CASE_PASS nested_composition_and_bgra");
        }

        // 3. A8Unorm swizzle ({A,A,A,1}) and Depth32Float swizzle ({R,R,R,1}) + RT parent view.
        {
            MTLTextureDescriptor *a8d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatA8Unorm
                                                                                           width:4 height:4 mipmapped:NO];
            a8d.usage = MTLTextureUsageShaderRead;
            a8d.storageMode = MTLStorageModeShared;
            a8d.swizzle = MTLTextureSwizzleChannelsMake(
                MTLTextureSwizzleAlpha, MTLTextureSwizzleAlpha, MTLTextureSwizzleAlpha, MTLTextureSwizzleOne);
            id<MTLTexture> a8 = [dev newTextureWithDescriptor:a8d];
            require(a8 != nil, @"A8 swizzle texture nil");
            uint8_t a8Bytes[16];
            memset(a8Bytes, 153, sizeof a8Bytes); // ~0.6
            [a8 replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:a8Bytes bytesPerRow:4];
            float got[4] = {0};
            sampleTex(dev, q, pso, a8, got, @"a8_aaa1");
            const float expA8[4] = { 0.6f, 0.6f, 0.6f, 1.0f };
            checkVec4(got, expA8, tol, @"a8_aaa1");

            if (!reference) {
                a8d.usage |= MTLTextureUsageRenderTarget;
                a8d.swizzle = MTLTextureSwizzleChannelsDefault;
                id<MTLTexture> atlas = [dev newTextureWithDescriptor:a8d];
                require(atlas != nil, @"A8 atlas with combined usage missing");
                const uint8_t rows[4][8] = {
                    {153, 153, 153, 153}, {153, 153, 153, 153},
                    {153, 153, 153, 153}, {153, 153, 153, 153},
                };
                const MTLRegion region = MTLRegionMake2D(0, 0, 4, 4);
                [atlas replaceRegion:region mipmapLevel:0 withBytes:rows bytesPerRow:sizeof rows[0]];
                const float expectedAlpha[4] = {0.0f, 0.0f, 0.0f, 0.6f};
                sampleTex(dev, q, pso, atlas, got, @"mutable_a8_alpha");
                checkVec4(got, expectedAlpha, tol, @"mutable_a8_alpha");

                id<MTLTexture> redView = [atlas newTextureViewWithPixelFormat:MTLPixelFormatR8Unorm];
                require(redView != nil, @"R8 view of A8 atlas missing");
                const float expectedRed[4] = {0.6f, 0.0f, 0.0f, 1.0f};
                sampleTex(dev, q, pso, redView, got, @"a8_to_r8_view");
                checkVec4(got, expectedRed, tol, @"a8_to_r8_view");

                a8d.pixelFormat = MTLPixelFormatR8Unorm;
                a8d.usage = MTLTextureUsageShaderRead;
                id<MTLTexture> redAtlas = [dev newTextureWithDescriptor:a8d];
                require(redAtlas != nil, @"R8 atlas missing");
                id<MTLTexture> alphaView = [redAtlas newTextureViewWithPixelFormat:MTLPixelFormatA8Unorm];
                require(alphaView != nil, @"A8 view of R8 atlas missing");
                id<MTLBuffer> staging = [dev newBufferWithLength:4 * 256 options:MTLResourceStorageModeShared];
                require(staging != nil, @"A8 upload buffer missing");
                for (NSUInteger row = 0; row < 4; row++)
                    memset((uint8_t *)staging.contents + row * 256, 153, 4);
                id<MTLCommandBuffer> blitCB = [q commandBuffer];
                id<MTLBlitCommandEncoder> blit = [blitCB blitCommandEncoder];
                require(blit != nil, @"A8 upload blit encoder missing");
                [blit copyFromBuffer:staging sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:4 * 256
                          sourceSize:region.size toTexture:alphaView destinationSlice:0 destinationLevel:0
                   destinationOrigin:region.origin];
                [blit endEncoding];
                finish(blitCB, @"r8_to_a8_upload");
                sampleTex(dev, q, pso, alphaView, got, @"r8_to_a8_view");
                checkVec4(got, expectedAlpha, tol, @"r8_to_a8_view");

                MTLRenderPassDescriptor *clearPass = [MTLRenderPassDescriptor renderPassDescriptor];
                clearPass.colorAttachments[0].texture = atlas;
                clearPass.colorAttachments[0].loadAction = MTLLoadActionClear;
                clearPass.colorAttachments[0].storeAction = MTLStoreActionStore;
                clearPass.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.3, 0.4, 0.8);
                id<MTLCommandBuffer> clearCB = [q commandBuffer];
                id<MTLRenderCommandEncoder> clear = [clearCB renderCommandEncoderWithDescriptor:clearPass];
                require(clear != nil, @"A8 clear encoder missing");
                [clear endEncoding];
                finish(clearCB, @"a8_clear");
                sampleTex(dev, q, pso, atlas, got, @"a8_clear_alpha");
                const float clearedAlpha[4] = {0.0f, 0.0f, 0.0f, 0.8f};
                checkVec4(got, clearedAlpha, tol, @"a8_clear_alpha");
                sampleTex(dev, q, pso, redView, got, @"a8_clear_red_view");
                const float clearedRed[4] = {0.8f, 0.0f, 0.0f, 1.0f};
                checkVec4(got, clearedRed, tol, @"a8_clear_red_view");
                puts("METAL3_SWIZZLE_CASE_PASS a8_attachment_clear");

                MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
                pd.vertexFunction = [lib newFunctionWithName:@"cover"];
                pd.fragmentFunction = [lib newFunctionWithName:@"mask"];
                MTLRenderPipelineColorAttachmentDescriptor *attachment = pd.colorAttachments[0];
                attachment.pixelFormat = MTLPixelFormatA8Unorm;
                attachment.writeMask = MTLColorWriteMaskAlpha;
                attachment.blendingEnabled = YES;
                attachment.sourceAlphaBlendFactor = MTLBlendFactorDestinationAlpha;
                attachment.destinationAlphaBlendFactor = MTLBlendFactorZero;
                id<MTLRenderPipelineState> drawMask = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
                require(drawMask != nil, [NSString stringWithFormat:@"A8 draw pipeline: %@", err]);
                clearPass.colorAttachments[0].loadAction = MTLLoadActionLoad;
                id<MTLCommandBuffer> draw = [q commandBuffer];
                id<MTLRenderCommandEncoder> render = [draw renderCommandEncoderWithDescriptor:clearPass];
                [render setRenderPipelineState:drawMask];
                [render setScissorRect:(MTLScissorRect){1, 1, 2, 2}];
                [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [render endEncoding];
                finish(draw, @"a8_blend");
                uint8_t mask[16];
                [atlas getBytes:mask bytesPerRow:4 fromRegion:region mipmapLevel:0];
                for (unsigned y = 0; y < 4; y++) for (unsigned x = 0; x < 4; x++) {
                    int expected = (x == 1 || x == 2) && (y == 1 || y == 2) ? 102 : 204;
                    require(abs((int)mask[y * 4 + x] - expected) <= 1, @"A8 coverage, blend or corner changed");
                }
            }

            // Render-target parent (identity swizzle) -> render clear -> swizzled sampling view.
            MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                           width:4 height:4 mipmapped:NO];
            rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            rtd.storageMode = MTLStorageModePrivate;
            id<MTLTexture> rt = [dev newTextureWithDescriptor:rtd];
            require(rt != nil, @"RT parent nil");
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, 0.6, 0.8);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rpd];
            require(renc != nil, @"render encoder nil");
            [renc endEncoding];
            finish(cb, @"clear_rt_parent");

            id<MTLTexture> rtSwz = [rt newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                         textureType:MTLTextureType2D
                                                              levels:NSMakeRange(0, 1)
                                                              slices:NSMakeRange(0, 1)
                                                             swizzle:MTLTextureSwizzleChannelsMake(
                                                                 MTLTextureSwizzleAlpha, MTLTextureSwizzleBlue,
                                                                 MTLTextureSwizzleGreen, MTLTextureSwizzleRed)];
            require(rtSwz != nil, @"swizzled view of RT|Read parent nil");
            sampleTex(dev, q, pso, rtSwz, got, @"rt_swizzled_view");
            const float expRtSwz[4] = { 0.8f, 0.6f, 0.4f, 0.2f };
            checkVec4(got, expRtSwz, tol, @"rt_swizzled_view");

            // Unswizzled sibling view of rt still reads original RGBA.
            id<MTLTexture> rtId = [rt newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
            require(rtId != nil, @"identity sibling view nil");
            sampleTex(dev, q, pso, rtId, got, @"rt_identity_sibling");
            const float expOrig[4] = { 0.2f, 0.4f, 0.6f, 0.8f };
            checkVec4(got, expOrig, tol, @"rt_identity_sibling");

            // Depth32Float cleared to 0.75, sampled through {R, R, Zero, One} swizzled view.
            MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                          width:4 height:4 mipmapped:NO];
            dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            dd.storageMode = MTLStorageModePrivate;
            id<MTLTexture> depth = [dev newTextureWithDescriptor:dd];
            require(depth != nil, @"Depth32Float parent nil");
            MTLRenderPassDescriptor *drpd = [MTLRenderPassDescriptor renderPassDescriptor];
            drpd.depthAttachment.texture = depth;
            drpd.depthAttachment.loadAction = MTLLoadActionClear;
            drpd.depthAttachment.storeAction = MTLStoreActionStore;
            drpd.depthAttachment.clearDepth = 0.75;
            cb = [q commandBuffer];
            renc = [cb renderCommandEncoderWithDescriptor:drpd];
            require(renc != nil, @"depth render encoder nil");
            [renc endEncoding];
            finish(cb, @"clear_depth_parent");

            id<MTLTexture> dView = [depth newTextureViewWithPixelFormat:MTLPixelFormatDepth32Float
                                                            textureType:MTLTextureType2D
                                                                 levels:NSMakeRange(0, 1)
                                                                 slices:NSMakeRange(0, 1)
                                                                swizzle:MTLTextureSwizzleChannelsMake(
                                                                    MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                                    MTLTextureSwizzleZero, MTLTextureSwizzleOne)];
            require(dView != nil, @"Depth32Float swizzled view nil");
            sampleTex(dev, q, pso, dView, got, @"depth_rr01");
            const float expDepth[4] = { 0.75f, 0.75f, 0.0f, 1.0f };
            checkVec4(got, expDepth, tol, @"depth_rr01");
            puts("METAL3_SWIZZLE_CASE_PASS a8_rt_and_depth");
        }

        // 4. Negative validation (candidate-strict checks; Apple validation layer aborts on invalid args).
        if (!reference) {
            MTLTextureSwizzleChannels swapRB = MTLTextureSwizzleChannelsMake(
                MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
            MTLTextureSwizzleChannels badCh = { (MTLTextureSwizzle)6, MTLTextureSwizzleGreen,
                MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha };

            MTLTextureDescriptor *dBadEnum = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                                width:4 height:4 mipmapped:NO];
            dBadEnum.usage = MTLTextureUsageShaderRead;
            dBadEnum.swizzle = badCh;
            require([dev newTextureWithDescriptor:dBadEnum] == nil, @"bad swizzle enum accepted on descriptor");

            MTLTextureDescriptor *dRT = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                           width:4 height:4 mipmapped:NO];
            dRT.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            dRT.swizzle = swapRB;
            require([dev newTextureWithDescriptor:dRT] == nil, @"non-identity descriptor swizzle accepted on RenderTarget");

            MTLTextureDescriptor *dWrite = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                              width:4 height:4 mipmapped:NO];
            dWrite.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
            dWrite.swizzle = swapRB;
            require([dev newTextureWithDescriptor:dWrite] == nil, @"non-identity descriptor swizzle accepted on ShaderWrite");

            MTLTextureDescriptor *dUnk = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                            width:4 height:4 mipmapped:NO];
            dUnk.usage = MTLTextureUsageUnknown;
            dUnk.swizzle = swapRB;
            require([dev newTextureWithDescriptor:dUnk] == nil, @"non-identity descriptor swizzle accepted on UsageUnknown");

            // Device-created and buffer-backed MTLTextureTypeTextureBuffer must refuse non-identity and bad-enum swizzle.
            MTLTextureDescriptor *dTexel = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                                  width:16
                                                                                        resourceOptions:MTLResourceStorageModeShared
                                                                                                  usage:MTLTextureUsageShaderRead];
            id<MTLBuffer> tbBuf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            require(tbBuf != nil, @"texel backing buffer nil");
            dTexel.swizzle = swapRB;
            require([dev newTextureWithDescriptor:dTexel] == nil, @"non-identity swizzle accepted on device texture buffer");
            require([tbBuf newTextureWithDescriptor:dTexel offset:0 bytesPerRow:0] == nil,
                    @"non-identity swizzle accepted on buffer-backed texture buffer");
            dTexel.swizzle = badCh;
            require([dev newTextureWithDescriptor:dTexel] == nil, @"bad swizzle enum accepted on device texture buffer");
            require([tbBuf newTextureWithDescriptor:dTexel offset:0 bytesPerRow:0] == nil,
                    @"bad swizzle enum accepted on buffer-backed texture buffer");

            // ShaderRead|ShaderWrite parent -> sampled swizzle view must succeed and strip ShaderWrite;
            // ShaderWrite-only parent (no ShaderRead) and bad swizzle enum must be refused.
            MTLTextureDescriptor *dSt = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                           width:4 height:4 mipmapped:NO];
            dSt.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> stTex = [dev newTextureWithDescriptor:dSt];
            require(stTex != nil, @"storage parent nil");
            id<MTLTexture> stSwzView = [stTex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                textureType:MTLTextureType2D
                                                                     levels:NSMakeRange(0, 1)
                                                                     slices:NSMakeRange(0, 1)
                                                                    swizzle:swapRB];
            require(stSwzView != nil, @"non-identity swizzle view refused on ShaderRead|ShaderWrite parent");
            require((stSwzView.usage & MTLTextureUsageShaderWrite) == 0,
                    @"non-identity swizzle view retained ShaderWrite usage");
            require([stTex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                             textureType:MTLTextureType2D
                                                  levels:NSMakeRange(0, 1)
                                                  slices:NSMakeRange(0, 1)
                                                 swizzle:badCh] == nil,
                    @"bad swizzle enum accepted on view");

            MTLTextureDescriptor *dWriteOnly = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                                  width:4 height:4 mipmapped:NO];
            dWriteOnly.usage = MTLTextureUsageShaderWrite;
            id<MTLTexture> writeOnly = [dev newTextureWithDescriptor:dWriteOnly];
            require(writeOnly != nil, @"write-only parent nil");
            require([writeOnly newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                 textureType:MTLTextureType2D
                                                      levels:NSMakeRange(0, 1)
                                                      slices:NSMakeRange(0, 1)
                                                     swizzle:swapRB] == nil,
                    @"non-identity swizzle view accepted on ShaderWrite-only parent without ShaderRead");

            // RenderTarget-only parent (no ShaderRead) -> swizzled view must be refused.
            MTLTextureDescriptor *dRtOnly = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                               width:4 height:4 mipmapped:NO];
            dRtOnly.usage = MTLTextureUsageRenderTarget;
            dRtOnly.storageMode = MTLStorageModePrivate;
            id<MTLTexture> rtOnly = [dev newTextureWithDescriptor:dRtOnly];
            require(rtOnly != nil, @"RT-only parent nil");
            require([rtOnly newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                              textureType:MTLTextureType2D
                                                   levels:NSMakeRange(0, 1)
                                                   slices:NSMakeRange(0, 1)
                                                  swizzle:swapRB] == nil,
                    @"non-identity swizzle view accepted on RT-only parent without ShaderRead");
            puts("METAL3_SWIZZLE_CASE_PASS negative_refusals");
        }

        printf("METAL3_SWIZZLE_PASS reference=%d\n", reference ? 1 : 0);
        return 0;
    }
}
