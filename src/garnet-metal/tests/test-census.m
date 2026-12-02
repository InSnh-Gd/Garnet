/*
 * test-census.m - Live macOS Metal fixture verifying public protocol conformance
 * across GarnetDevice and every primary Metal object family under GARNET_CENSUS=1.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>

static int g_checks = 0;
static int g_fails = 0;

static void check_proto(id obj, Protocol *proto, const char *label) {
    g_checks++;
    if (!obj) {
        fprintf(stderr, "CENSUS_FAIL %s: nil object\n", label);
        g_fails++;
        return;
    }
    if (![obj conformsToProtocol:proto]) {
        fprintf(stderr, "CENSUS_FAIL %s: class %s does not conform to %s\n",
                label, class_getName([obj class]), protocol_getName(proto));
        g_fails++;
        return;
    }
    unsigned int count = 0;
    struct objc_method_description *req =
        protocol_copyMethodDescriptionList(proto, YES, YES, &count);
    for (unsigned int i = 0; i < count; ++i) {
        if (![obj respondsToSelector:req[i].name]) {
            fprintf(stderr, "CENSUS_FAIL %s: missing required selector %s\n",
                    label, sel_getName(req[i].name));
            g_fails++;
        }
    }
    free(req);
}

static id<MTLDevice> pick_device(void) {
    NSArray<id<MTLDevice>> *devs = MTLCopyAllDevices();
    for (id<MTLDevice> d in devs) {
        if ([d.name containsString:@"Garnet"] || [d.name containsString:@"Radeon"])
            return d;
    }
    return MTLCreateSystemDefaultDevice();
}

int main(void) {
    @autoreleasepool {
        setenv("GARNET_CENSUS", "1", 1);
        id<MTLDevice> dev = pick_device();
        check_proto(dev, @protocol(MTLDevice), "device");
        if (!dev) return 1;

        id<MTLCommandQueue> q = [dev newCommandQueue];
        check_proto(q, @protocol(MTLCommandQueue), "commandQueue");

        id<MTLBuffer> buf = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        check_proto(buf, @protocol(MTLBuffer), "buffer");

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:64
                                                                                     height:64
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        check_proto(tex, @protocol(MTLTexture), "texture");

        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 1024 * 1024;
        hd.storageMode = MTLStorageModePrivate;
        id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
        check_proto(heap, @protocol(MTLHeap), "heap");

        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        check_proto(smp, @protocol(MTLSamplerState), "sampler");

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        check_proto(dss, @protocol(MTLDepthStencilState), "depthStencil");

        id<MTLFence> fence = [dev newFence];
        check_proto(fence, @protocol(MTLFence), "fence");

        NSError *err = nil;
        NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
                        @"vertex float4 vs_main(uint vid [[vertex_id]]) { return float4(0,0,0,1); }\n"
                        @"fragment float4 fs_main() { return float4(1,0,0,1); }\n"
                        @"kernel void cs_main(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) { out[tid] = tid; }\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        check_proto(lib, @protocol(MTLLibrary), "library");
        id<MTLFunction> vs = [lib newFunctionWithName:@"vs_main"];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_main"];
        id<MTLFunction> cs = [lib newFunctionWithName:@"cs_main"];
        check_proto(vs, @protocol(MTLFunction), "vertexFunction");
        check_proto(cs, @protocol(MTLFunction), "computeFunction");

        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs;
        rpd.fragmentFunction = fs;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        check_proto(rpso, @protocol(MTLRenderPipelineState), "renderPSO");

        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:cs error:&err];
        check_proto(cpso, @protocol(MTLComputePipelineState), "computePSO");

        id<MTLCommandBuffer> cb = [q commandBuffer];
        check_proto(cb, @protocol(MTLCommandBuffer), "commandBuffer");

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        check_proto(ce, @protocol(MTLComputeCommandEncoder), "computeEncoder");
        [ce endEncoding];

        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        check_proto(be, @protocol(MTLBlitCommandEncoder), "blitEncoder");
        [be endEncoding];

        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = tex;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass];
        check_proto(re, @protocol(MTLRenderCommandEncoder), "renderEncoder");
        [re endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
            fprintf(stderr, "CENSUS_FAIL commandBuffer status=%lu err=%s\n",
                    (unsigned long)cb.status, cb.error.localizedDescription.UTF8String);
            g_fails++;
        }

        if (@available(macOS 15.0, *)) {
            if ([dev respondsToSelector:@selector(newResidencySetWithDescriptor:error:)]) {
                MTLResidencySetDescriptor *rsd = [MTLResidencySetDescriptor new];
                rsd.initialCapacity = 8;
                id<MTLResidencySet> rset = [dev newResidencySetWithDescriptor:rsd error:&err];
                check_proto(rset, @protocol(MTLResidencySet), "residencySet");
            }
        }
    }
    if (g_fails) {
        fprintf(stderr, "CENSUS_FAIL %d/%d failed\n", g_fails, g_checks);
        return 1;
    }
    printf("CENSUS_PASS checks=%d\n", g_checks);
    return 0;
}
