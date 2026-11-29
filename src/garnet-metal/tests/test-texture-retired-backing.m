// A heap texture stays viewable after makeAliasable: Metal leaves the object valid and only its
// contents undefined, so newTextureView must not return nil when the backing was retired.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static void fail(NSString *message) __attribute__((noreturn));
static void fail(NSString *message) {
    fprintf(stderr, "TEXTURE_RETIRED_BACKING_FAIL %s\n", message.UTF8String);
    exit(1);
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) fail(@"no Metal device");

        MTLHeapDescriptor *heapDescriptor = [MTLHeapDescriptor new];
        heapDescriptor.size = 4u << 20;
        heapDescriptor.storageMode = MTLStorageModePrivate;
        id<MTLHeap> heap = [device newHeapWithDescriptor:heapDescriptor];
        if (!heap) fail(@"no heap");

        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
            MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        descriptor.storageMode = MTLStorageModePrivate;
        id<MTLTexture> root = [heap newTextureWithDescriptor:descriptor];
        if (!root) fail(@"no texture from the heap");

        [root makeAliasable];
        id<MTLTexture> view = [root newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
        if (!view) fail(@"view of a retired backing returned nil");
        if (view.width != root.width || view.height != root.height)
            fail(@"rebuilt view geometry differs from the parent");

        id<MTLTexture> nested = [view newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
            textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
        if (!nested) fail(@"nested view of a rebuilt backing returned nil");

        printf("TEXTURE_RETIRED_BACKING_PASS device=%s\n", device.name.UTF8String);
        return 0;
    }
}
