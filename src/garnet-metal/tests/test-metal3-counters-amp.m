/*
 * test-metal3-counters-amp.m - Live macOS Metal 3 fixture testing timestamp counter sampling
 * and vertex amplification (count = 2) into layered / multi-viewport render targets.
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

static NSString *const kAmpSrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"struct AmpOut {\n"
    @"    float4 pos [[position]];\n"
    @"    uint layer [[render_target_array_index]];\n"
    @"    float4 col;\n"
    @"};\n"
    @"vertex AmpOut vs_amp(uint vid [[vertex_id]], ushort amp_id [[amplification_id]]) {\n"
    @"    float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
    @"    AmpOut o;\n"
    @"    o.pos = float4(p[vid], 0.0, 1.0);\n"
    @"    o.layer = (uint)amp_id;\n"
    @"    o.col = (amp_id == 0) ? float4(1,0,0,1) : float4(0,0,1,1);\n"
    @"    return o;\n"
    @"}\n"
    @"fragment float4 fs_amp(AmpOut in [[stage_in]]) { return in.col; }\n"
    @"kernel void cs_burn(device uint *buf [[buffer(0)]], uint tid [[thread_position_in_grid]]) {\n"
    @"    uint acc = tid; for (uint i = 0; i < 64; ++i) acc = acc * 1664525u + 1013904223u;\n"
    @"    buf[tid] = acc;\n"
    @"}\n";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = pick_device();
        if (!dev) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kAmpSrc options:nil error:&err];
        if (!lib) return 1;

        /* 1. Timestamp counter sampling around a compute pass. */
        id<MTLCounterSet> tsSet = nil;
        for (id<MTLCounterSet> cs in dev.counterSets) {
            if ([cs.name isEqualToString:MTLCommonCounterSetTimestamp]) { tsSet = cs; break; }
        }
        id<MTLCounterSampleBuffer> csb = nil;
        if (tsSet) {
            MTLCounterSampleBufferDescriptor *csd = [MTLCounterSampleBufferDescriptor new];
            csd.counterSet = tsSet;
            csd.storageMode = MTLStorageModeShared;
            csd.sampleCount = 4;
            csb = [dev newCounterSampleBufferWithDescriptor:csd error:&err];
        }

        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_burn"] error:&err];
        id<MTLBuffer> burnBuf = [dev newBufferWithLength:4096 options:MTLResourceStorageModePrivate];

        /* 2. Vertex amplification (count = 2) into 2-slice 2D array texture. */
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_amp"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_amp"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.maxVertexAmplificationCount = 2;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!cpso || !rpso) return 1;

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.textureType = MTLTextureType2DArray;
        td.arrayLength = 2;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> arrTex = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> rb0 = [dev newBufferWithLength:256 * 16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> rb1 = [dev newBufferWithLength:256 * 16 options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLComputePassDescriptor *cp = [MTLComputePassDescriptor computePassDescriptor];
        if (csb) {
            cp.sampleBufferAttachments[0].sampleBuffer = csb;
            cp.sampleBufferAttachments[0].startOfEncoderSampleIndex = 0;
            cp.sampleBufferAttachments[0].endOfEncoderSampleIndex = 1;
        }
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoderWithDescriptor:cp];
        [ce setComputePipelineState:cpso];
        [ce setBuffer:burnBuf offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(1024, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = arrTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.renderTargetArrayLength = 2;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rpso];
        MTLVertexAmplificationViewMapping maps[2] = { { 0, 0 }, { 0, 1 } };
        [re setVertexAmplificationCount:2 viewMappings:maps];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];

        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:arrTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(16, 16, 1) toBuffer:rb0 destinationOffset:0
          destinationBytesPerRow:256 destinationBytesPerImage:256 * 16];
        [be copyFromTexture:arrTex sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(16, 16, 1) toBuffer:rb1 destinationOffset:0
          destinationBytesPerRow:256 destinationBytesPerImage:256 * 16];
        [be endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 1;

        if (csb) {
            NSData *data = [csb resolveCounterRange:NSMakeRange(0, 2)];
            if (data.length >= 2 * sizeof(uint64_t)) {
                const uint64_t *ts = (const uint64_t *)data.bytes;
                if (ts[0] == 0u || ts[1] < ts[0]) {
                    fprintf(stderr, "COUNTERS_AMP_FAIL timestamps=(%llu, %llu)\n",
                            (unsigned long long)ts[0], (unsigned long long)ts[1]);
                    return 1;
                }
            }
        }

        const uint8_t *p0 = (const uint8_t *)rb0.contents + 4 * 256 + 4 * 4;
        const uint8_t *p1 = (const uint8_t *)rb1.contents + 4 * 256 + 4 * 4;
        if (p0[0] < 250 || p0[2] > 4 || p1[0] > 4 || p1[2] < 250) {
            fprintf(stderr, "COUNTERS_AMP_FAIL slice0=(%u,%u,%u) slice1=(%u,%u,%u)\n",
                    p0[0], p0[1], p0[2], p1[0], p1[1], p1[2]);
            return 1;
        }
    }
    printf("METAL3_COUNTERS_AMP_PASS counters=1 amp_views=2\n");
    return 0;
}
