#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/QuartzCore.h>
#include <assert.h>
#include <string.h>
#include "../../garnet-fx/garnet_fx_pacing.h"

static id<MTLTexture> fx_texture(id<MTLDevice> device, MTLPixelFormat format, NSUInteger extent, MTLTextureUsage usage) {
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:extent height:extent mipmapped:NO];
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = usage;
    id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor];
    assert(texture);
    return texture;
}

static void fx_clear(id<MTLCommandBuffer> command, id<MTLTexture> texture, double red, double green, double blue) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(red, green, blue, 1);
    id<MTLRenderCommandEncoder> render = [command renderCommandEncoderWithDescriptor:pass];
    assert(render);
    [render endEncoding];
}

static void fx_finish(id<MTLCommandBuffer> command) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [command addCompletedHandler:^(id<MTLCommandBuffer> finished) {
        if (finished.error) fprintf(stderr, "%s\n", finished.error.localizedDescription.UTF8String);
        dispatch_semaphore_signal(done);
    }];
    [command commit];
    assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
    assert(command.status == MTLCommandBufferStatusCompleted);
}

static void verify_presentation(id<MTLDevice> device) API_AVAILABLE(macos(26.0)) {
    enum { input = 128, output = 256 };
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp finishLaunching];
    NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, output, output)
        styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
    window.title = @"MetalFX Presentation Test";
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatRGBA16Float;
    layer.framebufferOnly = NO;
    layer.drawableSize = CGSizeMake(output, output);
    layer.maximumDrawableCount = 3;
    window.contentView.layer = layer;
    window.contentView.wantsLayer = YES;
    [window center];
    [window makeKeyAndOrderFront:nil];
    const NSInteger refresh = window.screen.maximumFramesPerSecond;
    assert(refresh > 0);
    const uint64_t period = NSEC_PER_SEC / (uint64_t)refresh;

    MTLFXFrameInterpolatorDescriptor *descriptor = [MTLFXFrameInterpolatorDescriptor new];
    descriptor.inputWidth = descriptor.inputHeight = input;
    descriptor.outputWidth = descriptor.outputHeight = output;
    descriptor.colorTextureFormat = descriptor.outputTextureFormat = MTLPixelFormatRGBA16Float;
    descriptor.depthTextureFormat = MTLPixelFormatR32Float;
    descriptor.motionTextureFormat = MTLPixelFormatRG16Float;
    id<MTLFXFrameInterpolator> interpolator = [descriptor newFrameInterpolatorWithDevice:device];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    assert(interpolator && queue);
    const MTLTextureUsage sourceUsage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> previous = fx_texture(device, descriptor.colorTextureFormat, output, sourceUsage);
    id<MTLTexture> current = fx_texture(device, descriptor.colorTextureFormat, output, sourceUsage);
    id<MTLTexture> midpoint = fx_texture(device, descriptor.outputTextureFormat, output, MTLTextureUsageShaderWrite);
    interpolator.colorTexture = current;
    interpolator.prevColorTexture = previous;
    interpolator.outputTexture = midpoint;
    interpolator.depthTexture = fx_texture(device, descriptor.depthTextureFormat, input, sourceUsage);
    interpolator.motionTexture = fx_texture(device, descriptor.motionTextureFormat, input, sourceUsage);
    interpolator.deltaTime = (float)(2.0 * period / NSEC_PER_SEC);
    id<MTLCommandBuffer> command = [queue commandBuffer];
    fx_clear(command, previous, 0.25, 0.5, 0.75);
    fx_clear(command, current, 0.25, 0.5, 0.75);
    fx_clear(command, interpolator.depthTexture, 0.5, 0, 0);
    fx_clear(command, interpolator.motionTexture, 0, 0, 0);
    interpolator.shouldResetHistory = YES;
    [interpolator encodeToCommandBuffer:command];
    fx_finish(command);

    id<CAMetalDrawable> drawables[] = {[layer nextDrawable], [layer nextDrawable], [layer nextDrawable]};
    command = [queue commandBuffer];
    interpolator.shouldResetHistory = NO;
    [interpolator encodeToCommandBuffer:command];
    id<MTLBlitCommandEncoder> copy = [command blitCommandEncoder];
    const id<MTLTexture> images[] = {previous, midpoint, current};
    assert(copy);
    for (NSUInteger index = 0; index < 3; ++index) {
        id<MTLTexture> destination = drawables[index].texture;
        assert(destination && destination.device == device);
        [copy copyFromTexture:images[index] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
            sourceSize:MTLSizeMake(output, output, 1) toTexture:destination destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
    }
    [copy endEncoding];
    fx_finish(command);

    const uint64_t ready = (uint64_t)(CACurrentMediaTime() * NSEC_PER_SEC);
    garnet_fx_presents presents;
    assert(garnet_fx_schedule(ready + 4 * period, ready, period, true, &presents));
    assert(presents.interpolated);
    const uint64_t targets[] = {presents.interpolated - period, presents.interpolated, presents.real};
    for (NSUInteger index = 0; index < 3; ++index)
        [drawables[index] presentAtTime:(CFTimeInterval)targets[index] / NSEC_PER_SEC];
    const CFTimeInterval timeout = CACurrentMediaTime() + 5;
    while (!drawables[2].presentedTime && CACurrentMediaTime() < timeout)
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
    CFTimeInterval previousTime = 0;
    for (NSUInteger index = 0; index < 3; ++index) {
        const CFTimeInterval actual = drawables[index].presentedTime;
        const CFTimeInterval target = (CFTimeInterval)targets[index] / NSEC_PER_SEC;
        printf("MetalFX drawable %lu target %.6f presented %.6f\n", (unsigned long)drawables[index].drawableID, target, actual);
        assert(actual > previousTime && actual - target >= -0.001 && actual - target < 3.0 / refresh);
        previousTime = actual;
    }
    [window orderOut:nil];
}

static void verify_factories(id<MTLDevice> device) API_AVAILABLE(macos(26.0)) {
    assert(![device supportsFamily:MTLGPUFamilyMetal4]);
    for (NSInteger family = 1001; family <= 1010; ++family)
        assert(![device supportsFamily:(MTLGPUFamily)family]);
    assert(![MTLFXTemporalDenoisedScalerDescriptor supportsDevice:device]);
    assert(![[MTLFXTemporalDenoisedScalerDescriptor new] newTemporalDenoisedScalerWithDevice:device]);

    MTLFXTemporalScalerDescriptor *temporal = [MTLFXTemporalScalerDescriptor new];
    temporal.inputWidth = temporal.inputHeight = 128;
    temporal.outputWidth = temporal.outputHeight = 256;
    temporal.colorTextureFormat = temporal.outputTextureFormat = MTLPixelFormatRGBA16Float;
    temporal.depthTextureFormat = MTLPixelFormatDepth32Float;
    temporal.motionTextureFormat = MTLPixelFormatRG16Float;
    assert([MTLFXTemporalScalerDescriptor supportsDevice:device]);
    id<MTLFXTemporalScaler> scaler = [temporal newTemporalScalerWithDevice:device];
    assert([scaler conformsToProtocol:@protocol(MTLFXTemporalScaler)] && scaler.outputWidth == 256);
    assert(scaler.colorTextureUsage == MTLTextureUsageShaderRead && scaler.outputTextureUsage == MTLTextureUsageShaderWrite);
    temporal.outputTextureFormat = MTLPixelFormatR8Uint;
    assert(![temporal newTemporalScalerWithDevice:device]);

    MTLFXFrameInterpolatorDescriptor *interpolation = [MTLFXFrameInterpolatorDescriptor new];
    interpolation.inputWidth = interpolation.inputHeight = 128;
    interpolation.outputWidth = interpolation.outputHeight = 256;
    interpolation.colorTextureFormat = interpolation.outputTextureFormat = MTLPixelFormatRGBA16Float;
    interpolation.depthTextureFormat = MTLPixelFormatDepth32Float;
    interpolation.motionTextureFormat = MTLPixelFormatRG16Float;
    interpolation.uiTextureFormat = MTLPixelFormatRGBA16Float;
    assert([MTLFXFrameInterpolatorDescriptor supportsDevice:device]);
    id<MTLFXFrameInterpolator> interpolator = [interpolation newFrameInterpolatorWithDevice:device];
    assert([interpolator conformsToProtocol:@protocol(MTLFXFrameInterpolator)] && interpolator.outputHeight == 256);
    interpolator.uiTextureComposited = YES;
    assert(interpolator.isUITextureComposited && interpolator.uiTextureUsage == MTLTextureUsageShaderRead);
    interpolation.depthTextureFormat = MTLPixelFormatR8Uint;
    assert(![interpolation newFrameInterpolatorWithDevice:device]);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc < 3 || argc > 4 || (strcmp(argv[2], "fsr3") && strcmp(argv[2], "fsr4")) ||
            (argc == 4 && strcmp(argv[3], "--present"))) {
            fputs("Usage: test-metalfx-factory GARNET_BUNDLE fsr3|fsr4 [--present]\n", stderr);
            return 2;
        }
        if (@available(macOS 26.0, *)) {
            setenv("GARNET_METALFX_BACKEND", argv[2], 1);
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            NSError *error = nil;
            if (![bundle loadAndReturnError:&error]) {
                fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
                return 1;
            }
            id<MTLDevice> device = [[[bundle classNamed:@"GarnetDevice"] alloc] init];
            assert(device);
            verify_factories(device);
            if (argc == 4) verify_presentation(device);
            puts("MetalFX public factory contract passed");
            return 0;
        }
        fputs("The MetalFX factory fixture requires macOS 26\n", stderr);
        return 2;
    }
}
