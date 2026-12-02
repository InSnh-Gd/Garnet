/*
 * test-occlusion-semantics.m - Live macOS Metal fixture validating render occlusion queries
 * under MTLVisibilityResultModeBoolean and MTLVisibilityResultModeCounting across multiple offsets.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>

static id<MTLDevice> pick_device(void) {
    for (id<MTLDevice> d in MTLCopyAllDevices()) {
        if ([d.name containsString:@"Garnet"] || [d.name containsString:@"Radeon"]) return d;
    }
    return MTLCreateSystemDefaultDevice();
}

static NSString *const kOccSrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"vertex float4 vs_occ(uint vid [[vertex_id]], constant float &z [[buffer(0)]]) {\n"
    @"    float2 p[3] = { float2(-0.5,-0.5), float2(0.5,-0.5), float2(-0.5,0.5) };\n"
    @"    return float4(p[vid], z, 1.0);\n"
    @"}\n"
    @"fragment float4 fs_occ() { return float4(0.2, 0.8, 0.4, 1.0); }\n";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = pick_device();
        if (!dev) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kOccSrc options:nil error:&err];
        if (!lib) return 1;

        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_occ"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_occ"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) return 1;

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        cd.usage = MTLTextureUsageRenderTarget;
        cd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> colorTex = [dev newTextureWithDescriptor:cd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> depthTex = [dev newTextureWithDescriptor:dd];

        id<MTLBuffer> visBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(visBuf.contents, 0xff, 64);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = depthTex;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.visibilityResultBuffer = visBuf;

        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:dss];

        /* Slot 0 (offset 0): Visible triangle at z=0.3 under Counting mode. */
        float zNear = 0.3f;
        [re setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
        [re setVertexBytes:&zNear length:sizeof(zNear) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        /* Slot 1 (offset 8): Occluded triangle behind z=0.3 (at z=0.8) under Counting mode. */
        float zFar = 0.8f;
        [re setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
        [re setVertexBytes:&zFar length:sizeof(zFar) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        /* Slot 2 (offset 16): Visible closer triangle at z=0.1 under Boolean mode. */
        float zCloser = 0.1f;
        [re setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:16];
        [re setVertexBytes:&zCloser length:sizeof(zCloser) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        /* Slot 3 (offset 24): Occluded triangle at z=0.9 under Boolean mode. */
        float zBehind = 0.9f;
        [re setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:24];
        [re setVertexBytes:&zBehind length:sizeof(zBehind) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        [re setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        [re endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 1;

        const uint64_t *res = (const uint64_t *)visBuf.contents;
        if (res[0] == 0u || res[1] != 0u || res[2] == 0u || res[3] != 0u) {
            fprintf(stderr, "OCCLUSION_FAIL slots=[%llu, %llu, %llu, %llu]\n",
                    (unsigned long long)res[0], (unsigned long long)res[1],
                    (unsigned long long)res[2], (unsigned long long)res[3]);
            return 1;
        }
    }
    printf("OCCLUSION_SEMANTICS_PASS slots=4\n");
    return 0;
}
