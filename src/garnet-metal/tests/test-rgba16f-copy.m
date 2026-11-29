// RGBA16Float is the four-channel texture format CoreML uses for feature maps. A compute copy
// exercises upload, sampling/storage binding, and readback without any convolution math.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>

static void fail(NSString *message) __attribute__((noreturn));
static void fail(NSString *message) {
    fprintf(stderr, "RGBA16F_COPY_FAIL %s\n", message.UTF8String);
    exit(1);
}

static const char *kSource =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "kernel void copy_rgba16f(texture2d<half, access::read> src [[texture(0)]],\n"
    "                         texture2d<half, access::write> dst [[texture(1)]],\n"
    "                         uint2 gid [[thread_position_in_grid]]) {\n"
    "  dst.write(src.read(gid), gid);\n"
    "}\n";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) fail(@"no Metal device");
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:[NSString stringWithUTF8String:kSource]
                                                      options:nil error:&error];
        if (!library) fail([NSString stringWithFormat:@"library: %@", error.localizedDescription]);
        id<MTLFunction> function = [library newFunctionWithName:@"copy_rgba16f"];
        if (!function) fail(@"function missing");
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        if (!pipeline) fail([NSString stringWithFormat:@"pipeline: %@", error.localizedDescription]);

        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
            MTLPixelFormatRGBA16Float width:4 height:4 mipmapped:NO];
        descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        descriptor.storageMode = MTLStorageModeShared;
        id<MTLTexture> source = [device newTextureWithDescriptor:descriptor];
        id<MTLTexture> destination = [device newTextureWithDescriptor:descriptor];
        if (!source || !destination) fail(@"texture allocation failed");

        enum { kBytesPerRow = 4 * 4 * 2 };
        uint16_t input[kBytesPerRow * 4 / 2];
        for (int y = 0; y < 4; y++) {
            for (int x = 0; x < 4; x++) {
                int i = (y * 8) + x * 4;
                input[i + 0] = (uint16_t)(x + 1);
                input[i + 1] = (uint16_t)(y + 1);
                input[i + 2] = (uint16_t)(x + y + 1);
                input[i + 3] = (uint16_t)1;
            }
        }
        [source replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:input bytesPerRow:kBytesPerRow];

        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> command = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:source atIndex:0];
        [encoder setTexture:destination atIndex:1];
        [encoder dispatchThreads:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
        [encoder endEncoding];
        [command commit];
        [command waitUntilCompleted];
        if (command.error) fail([NSString stringWithFormat:@"command: %@", command.error.localizedDescription]);

        uint16_t output[kBytesPerRow * 4 / 2] = {0};
        [destination getBytes:output bytesPerRow:kBytesPerRow fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
        for (int i = 0; i < kBytesPerRow * 4 / 2; i++)
            if (input[i] != output[i])
                fail([NSString stringWithFormat:@"texel %d: got %u expected %u", i, output[i], input[i]]);
        printf("RGBA16F_COPY_PASS device=%s\n", device.name.UTF8String);
        return 0;
    }
}
