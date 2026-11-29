#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#include <assert.h>
#include <string.h>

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
        if (argc != 3 || (strcmp(argv[2], "fsr3") && strcmp(argv[2], "fsr4"))) {
            fputs("Usage: test-metalfx-factory GARNET_BUNDLE fsr3|fsr4\n", stderr);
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
            puts("MetalFX public factory contract passed");
            return 0;
        }
        fputs("The MetalFX factory fixture requires macOS 26\n", stderr);
        return 2;
    }
}
