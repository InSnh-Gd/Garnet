#include "garnet_metal_internal.h"
#include "garnet_fsr3_metal.h"

#import <MetalFX/MTLFXTemporalScaler.h>
#import <MetalFX/MTLFXFrameInterpolator.h>
#if __has_include(<Metal/MTL4ArgumentTable.h>) && __has_include(<Metal/MTL4CommandBuffer.h>)
#include "garnet_mtl4_enc.h"
#endif
#if __has_include(<MetalFX/MTL4FXTemporalScaler.h>) && __has_include(<MetalFX/MTL4FXFrameInterpolator.h>) && \
    __has_include(<Metal/MTL4ArgumentTable.h>) && __has_include(<Metal/MTL4CommandBuffer.h>) && \
    __has_include(<Metal/MTL4Compiler.h>)
#import <Metal/MTL4Compiler.h>
#import <MetalFX/MTL4FXTemporalScaler.h>
#import <MetalFX/MTL4FXFrameInterpolator.h>
#define GARNET_HAS_MTL4FX 1
#else
#define GARNET_HAS_MTL4FX 0
#endif

@interface GarnetFSR3Base : NSObject
@property (nonatomic, strong) GarnetFSR3Context *context;
@property (nonatomic, strong) id<MTLDevice> device;
@property (nonatomic, strong, nullable) id<MTLTexture> colorTexture, depthTexture, motionTexture, outputTexture;
@property (nonatomic, strong, nullable) id<MTLFence> fence;
@property (nonatomic) MTLPixelFormat colorTextureFormat, depthTextureFormat, motionTextureFormat, outputTextureFormat;
@property (nonatomic) NSUInteger inputWidth, inputHeight, outputWidth, outputHeight;
@property (nonatomic) float motionVectorScaleX, motionVectorScaleY, jitterOffsetX, jitterOffsetY;
@property (nonatomic, getter=isDepthReversed) BOOL depthReversed;
- (BOOL)rdna4TexturesMatch;
- (RDNA4CommandBuffer *)rdna4Command:(id)commandBuffer;
- (MTLTextureUsage)colorTextureUsage;
- (MTLTextureUsage)depthTextureUsage;
- (MTLTextureUsage)motionTextureUsage;
- (MTLTextureUsage)outputTextureUsage;
@end

static BOOL garnet_fx_texture_matches(id<MTLTexture> texture, MTLPixelFormat format, NSUInteger width, NSUInteger height) {
    return texture && texture.pixelFormat == format && texture.width == width && texture.height == height;
}

@implementation GarnetFSR3Base
- (MTLTextureUsage)colorTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)depthTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)motionTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)outputTextureUsage { return MTLTextureUsageShaderWrite; }
- (BOOL)rdna4TexturesMatch {
    return garnet_fx_texture_matches(self.depthTexture, self.depthTextureFormat, self.inputWidth, self.inputHeight) &&
        garnet_fx_texture_matches(self.motionTexture, self.motionTextureFormat, self.inputWidth, self.inputHeight) &&
        garnet_fx_texture_matches(self.outputTexture, self.outputTextureFormat, self.outputWidth, self.outputHeight);
}
- (RDNA4CommandBuffer *)rdna4Command:(id)commandBuffer {
    if ([commandBuffer isKindOfClass:RDNA4CommandBuffer.class]) {
        if ([(id<MTLCommandBuffer>)commandBuffer device] != self.device)
            [NSException raise:NSInvalidArgumentException format:@"FSR requires a Garnet command buffer from the same device"];
        return (RDNA4CommandBuffer *)commandBuffer;
    }
#if __has_include(<Metal/MTL4ArgumentTable.h>) && __has_include(<Metal/MTL4CommandBuffer.h>)
    if (@available(macOS 26.0, *)) {
        if ([commandBuffer conformsToProtocol:@protocol(RDNA4MTL4EncoderOwner)]) {
            id<RDNA4MTL4EncoderOwner> mtl4 = (id<RDNA4MTL4EncoderOwner>)commandBuffer;
            if (mtl4.device != self.device)
                [NSException raise:NSInvalidArgumentException format:@"FSR requires a Garnet command buffer from the same device"];
            RDNA4CommandBuffer *recording = [mtl4 rdna4ActiveFXRecording];
            if (!recording)
                [NSException raise:NSInternalInconsistencyException format:@"Cannot initialize Metal 4 recording for FSR"];
            return recording;
        }
    }
#endif
    [NSException raise:NSInvalidArgumentException format:@"FSR requires a Garnet command buffer from the same device"];
    return nil;
}
@end

static BOOL garnet_fx_dimensions(NSUInteger inputWidth, NSUInteger inputHeight, NSUInteger outputWidth, NSUInteger outputHeight) {
    return inputWidth && inputHeight && inputWidth <= outputWidth && inputHeight <= outputHeight &&
        outputWidth <= RDNA4R.lim.maxImageDimension2D && outputHeight <= RDNA4R.lim.maxImageDimension2D;
}

static BOOL garnet_fx_depth_motion(MTLPixelFormat depth, MTLPixelFormat motion) {
    return (depth == MTLPixelFormatDepth32Float || depth == MTLPixelFormatR32Float) && motion == MTLPixelFormatRG16Float;
}

static void garnet_fx_record_result(RDNA4CommandBuffer *command, VkResult result) {
    if (result != VK_SUCCESS) [command rdna4Fail:[NSString stringWithFormat:@"FSR encoding failed (%d)", result]];
}

API_AVAILABLE(macos(14.4))
@interface GarnetFSR3TemporalScalerCore : GarnetFSR3Base
@property (nonatomic) NSUInteger inputContentWidth, inputContentHeight;
@property (nonatomic, strong, nullable) id<MTLTexture> reactiveMaskTexture, exposureTexture;
@property (nonatomic) float preExposure;
@property (nonatomic) BOOL reset;
@property (nonatomic, readonly) float inputContentMinScale, inputContentMaxScale;
@property (nonatomic, readonly) MTLPixelFormat reactiveMaskTextureFormat;
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLFXTemporalScalerDescriptor *)desc;
- (MTLTextureUsage)reactiveTextureUsage;
- (void)rdna4EncodeCommand:(id)commandBuffer;
@end

@implementation GarnetFSR3TemporalScalerCore {
    BOOL _dynamicInput, _autoExposure;
    float _inputContentMinScale, _inputContentMaxScale;
    MTLPixelFormat _reactiveMaskTextureFormat;
}
@synthesize inputContentMinScale = _inputContentMinScale;
@synthesize inputContentMaxScale = _inputContentMaxScale;
@synthesize reactiveMaskTextureFormat = _reactiveMaskTextureFormat;
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLFXTemporalScalerDescriptor *)desc {
    if (!garnet_fx_dimensions(desc.inputWidth, desc.inputHeight, desc.outputWidth, desc.outputHeight) ||
        !garnet_fx_depth_motion(desc.depthTextureFormat, desc.motionTextureFormat) || desc.outputTextureFormat != MTLPixelFormatRGBA16Float ||
        (desc.colorTextureFormat != MTLPixelFormatRGBA16Float && desc.colorTextureFormat != MTLPixelFormatRGBA8Unorm &&
         desc.colorTextureFormat != MTLPixelFormatBGRA8Unorm) ||
        (desc.isReactiveMaskTextureEnabled && desc.reactiveMaskTextureFormat != MTLPixelFormatR8Unorm)) return nil;
    if (!(self = [super init])) return nil;
    self.device = device;
    self.inputWidth = self.inputContentWidth = desc.inputWidth;
    self.inputHeight = self.inputContentHeight = desc.inputHeight;
    self.outputWidth = desc.outputWidth;
    self.outputHeight = desc.outputHeight;
    self.colorTextureFormat = desc.colorTextureFormat;
    self.depthTextureFormat = desc.depthTextureFormat;
    self.motionTextureFormat = desc.motionTextureFormat;
    self.outputTextureFormat = desc.outputTextureFormat;
    self.motionVectorScaleX = self.motionVectorScaleY = self.preExposure = 1.0f;
    _reactiveMaskTextureFormat = desc.isReactiveMaskTextureEnabled ? desc.reactiveMaskTextureFormat : MTLPixelFormatInvalid;
    _dynamicInput = desc.isInputContentPropertiesEnabled;
    _autoExposure = desc.isAutoExposureEnabled;
    _inputContentMinScale = _dynamicInput ? desc.inputContentMinScale : 1.0f;
    _inputContentMaxScale = _dynamicInput ? desc.inputContentMaxScale : 1.0f;
    const garnet_fsr3_effect_config config = {{(uint32_t)self.inputWidth, (uint32_t)self.inputHeight},
        {(uint32_t)self.outputWidth, (uint32_t)self.outputHeight}, false,
        self.colorTextureFormat == MTLPixelFormatRGBA16Float, (bool)_autoExposure};
    const garnet_fx_effect_desc_t provider = {.input_extent = config.max_render, .output_extent = config.display,
        .color_format = self.colorTextureFormat == MTLPixelFormatRGBA16Float ? VK_FORMAT_R16G16B16A16_SFLOAT :
            self.colorTextureFormat == MTLPixelFormatBGRA8Unorm ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM,
        .depth_format = self.depthTextureFormat == MTLPixelFormatDepth32Float ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R32_SFLOAT,
        .motion_format = VK_FORMAT_R16G16_SFLOAT, .output_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .reactive_mask_format = desc.isReactiveMaskTextureEnabled ? VK_FORMAT_R8_UNORM : VK_FORMAT_UNDEFINED,
        .hdr = config.hdr, .auto_exposure = config.auto_exposure};
    self.context = [[GarnetFSR3Context alloc] initWithDevice:device config:config descriptor:provider interpolation:NO];
    return self.context ? self : nil;
}
- (MTLTextureUsage)reactiveTextureUsage { return MTLTextureUsageShaderRead; }
- (void)rdna4EncodeCommand:(id)commandBuffer {
    RDNA4CommandBuffer *command = [self rdna4Command:commandBuffer];
    id<MTLTexture> exposure = _autoExposure ? nil : self.exposureTexture;
    if (![self rdna4TexturesMatch] || !garnet_fx_texture_matches(self.colorTexture, self.colorTextureFormat, self.inputWidth, self.inputHeight) ||
        (self.reactiveMaskTexture && !garnet_fx_texture_matches(self.reactiveMaskTexture, _reactiveMaskTextureFormat, self.inputWidth, self.inputHeight)) ||
        (exposure && !garnet_fx_texture_matches(exposure, MTLPixelFormatR16Float, 1, 1)) ||
        !self.inputContentWidth || !self.inputContentHeight || self.inputContentWidth > self.inputWidth || self.inputContentHeight > self.inputHeight ||
        (!_dynamicInput && (self.inputContentWidth != self.inputWidth || self.inputContentHeight != self.inputHeight))) {
        [command rdna4Fail:@"Invalid FSR temporal scaler inputs"];
        return;
    }
    const GarnetFXImageBinding bindings[] = {{self.colorTexture, 0}, {self.depthTexture, 0}, {self.motionTexture, 0},
        {self.outputTexture, VK_FORMAT_R16G16B16A16_SFLOAT}, {self.reactiveMaskTexture, 0}, {exposure, 0}};
    const garnet_fsr3_frame frame = {.render_size = {(uint32_t)self.inputContentWidth, (uint32_t)self.inputContentHeight},
        .jitter = {self.jitterOffsetX, self.jitterOffsetY}, .motion_scale = {self.motionVectorScaleX, self.motionVectorScaleY},
        .time_delta_ms = 16.667f, .near_plane = 0.1f, .far_plane = 1000.0f, .vertical_fov = 1.0f, .reset = self.reset};
    garnet_fx_record_result(command, [self.context encode:command bindings:bindings fence:self.fence frame:frame
                                            reversedDepth:self.isDepthReversed preExposure:self.preExposure]);
}
@end

API_AVAILABLE(macos(14.4))
@interface GarnetFSR3TemporalScaler : GarnetFSR3TemporalScalerCore <MTLFXTemporalScaler>
@end

@implementation GarnetFSR3TemporalScaler
- (void)encodeToCommandBuffer:(id<MTLCommandBuffer>)commandBuffer {
    [self rdna4EncodeCommand:commandBuffer];
}
@end

#if GARNET_HAS_MTL4FX
API_AVAILABLE(macos(26.0))
@interface GarnetFSR3MTL4TemporalScaler : GarnetFSR3TemporalScalerCore <MTL4FXTemporalScaler>
@end

@implementation GarnetFSR3MTL4TemporalScaler
- (void)encodeToCommandBuffer:(id<MTL4CommandBuffer>)commandBuffer {
    [self rdna4EncodeCommand:commandBuffer];
}
@end
#endif

API_AVAILABLE(macos(26.0))
@interface GarnetFSR3FrameInterpolatorCore : GarnetFSR3Base
@property (nonatomic, strong, nullable) id<MTLTexture> prevColorTexture;
@property (nonatomic, strong, nullable, setter=setUITexture:) id<MTLTexture> uiTexture;
@property (nonatomic, getter=isUITextureComposited, setter=setIsUITextureComposited:) BOOL uiTextureComposited;
@property (nonatomic) float deltaTime, nearPlane, farPlane, fieldOfView, aspectRatio;
@property (nonatomic) BOOL shouldResetHistory;
@property (nonatomic, readonly) MTLPixelFormat uiTextureFormat;
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLFXFrameInterpolatorDescriptor *)desc;
- (MTLTextureUsage)uiTextureUsage;
- (void)rdna4EncodeCommand:(id)commandBuffer;
@end

@implementation GarnetFSR3FrameInterpolatorCore {
    MTLPixelFormat _uiTextureFormat;
}
@synthesize uiTextureFormat = _uiTextureFormat;
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLFXFrameInterpolatorDescriptor *)desc {
    if (!garnet_fx_dimensions(desc.inputWidth, desc.inputHeight, desc.outputWidth, desc.outputHeight) ||
        !garnet_fx_depth_motion(desc.depthTextureFormat, desc.motionTextureFormat) || desc.scaler ||
        desc.colorTextureFormat != MTLPixelFormatRGBA16Float || desc.outputTextureFormat != MTLPixelFormatRGBA16Float ||
        (desc.uiTextureFormat != MTLPixelFormatInvalid && desc.uiTextureFormat != MTLPixelFormatRGBA8Unorm &&
         desc.uiTextureFormat != MTLPixelFormatRGBA16Float)) return nil;
    if (!(self = [super init])) return nil;
    self.device = device;
    self.inputWidth = desc.inputWidth;
    self.inputHeight = desc.inputHeight;
    self.outputWidth = desc.outputWidth;
    self.outputHeight = desc.outputHeight;
    self.colorTextureFormat = desc.colorTextureFormat;
    self.depthTextureFormat = desc.depthTextureFormat;
    self.motionTextureFormat = desc.motionTextureFormat;
    self.outputTextureFormat = desc.outputTextureFormat;
    _uiTextureFormat = desc.uiTextureFormat;
    self.motionVectorScaleX = self.motionVectorScaleY = 1.0f;
    self.deltaTime = 1.0f / 60.0f;
    self.nearPlane = 0.1f;
    self.farPlane = 1000.0f;
    self.fieldOfView = 60.0f;
    self.aspectRatio = (float)self.inputWidth / self.inputHeight;
    const garnet_fsr3_effect_config config = {{(uint32_t)self.inputWidth, (uint32_t)self.inputHeight},
        {(uint32_t)self.outputWidth, (uint32_t)self.outputHeight}, false, false, false};
    const garnet_fx_effect_desc_t provider = {.input_extent = config.max_render, .output_extent = config.display,
        .color_format = VK_FORMAT_R16G16B16A16_SFLOAT, .output_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .depth_format = self.depthTextureFormat == MTLPixelFormatDepth32Float ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R32_SFLOAT,
        .motion_format = VK_FORMAT_R16G16_SFLOAT, .ui_format = _uiTextureFormat == MTLPixelFormatInvalid ? VK_FORMAT_UNDEFINED :
            _uiTextureFormat == MTLPixelFormatRGBA16Float ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM};
    self.context = [[GarnetFSR3Context alloc] initWithDevice:device config:config descriptor:provider interpolation:YES];
    return self.context ? self : nil;
}
- (MTLTextureUsage)uiTextureUsage { return MTLTextureUsageShaderRead; }
- (void)rdna4EncodeCommand:(id)commandBuffer {
    RDNA4CommandBuffer *command = [self rdna4Command:commandBuffer];
    id<MTLTexture> previous = self.prevColorTexture ?: (self.shouldResetHistory ? self.colorTexture : nil);
    if (![self rdna4TexturesMatch] || (self.isUITextureComposited && !self.uiTexture) ||
        (self.uiTexture && !garnet_fx_texture_matches(self.uiTexture, self.uiTextureFormat, self.outputWidth, self.outputHeight)) ||
        !garnet_fx_texture_matches(self.colorTexture, self.colorTextureFormat, self.outputWidth, self.outputHeight) ||
        !garnet_fx_texture_matches(previous, self.colorTextureFormat, self.outputWidth, self.outputHeight)) {
        [command rdna4Fail:@"Invalid FSR frame interpolator inputs"];
        return;
    }
    const GarnetFXImageBinding bindings[] = {{self.colorTexture, 0}, {self.depthTexture, 0}, {self.motionTexture, 0},
        {self.outputTexture, VK_FORMAT_R16G16B16A16_SFLOAT}, {previous, 0}, {self.uiTexture, 0}};
    const garnet_fsr3_frame frame = {.render_size = {(uint32_t)self.inputWidth, (uint32_t)self.inputHeight},
        .jitter = {self.jitterOffsetX, self.jitterOffsetY}, .motion_scale = {self.motionVectorScaleX, self.motionVectorScaleY},
        .time_delta_ms = self.deltaTime * 1000.0f, .near_plane = self.nearPlane, .far_plane = self.farPlane,
        .vertical_fov = self.fieldOfView * (3.14159265358979323846f / 180.0f), .reset = self.shouldResetHistory,
        .ui_already_composited = self.isUITextureComposited};
    garnet_fx_record_result(command, [self.context encode:command bindings:bindings fence:self.fence frame:frame
                                            reversedDepth:self.isDepthReversed preExposure:1.0f]);
}
@end

API_AVAILABLE(macos(26.0))
@interface GarnetFSR3FrameInterpolator : GarnetFSR3FrameInterpolatorCore <MTLFXFrameInterpolator>
@end

@implementation GarnetFSR3FrameInterpolator
- (void)encodeToCommandBuffer:(id<MTLCommandBuffer>)commandBuffer {
    [self rdna4EncodeCommand:commandBuffer];
}
@end

#if GARNET_HAS_MTL4FX
API_AVAILABLE(macos(26.0))
@interface GarnetFSR3MTL4FrameInterpolator : GarnetFSR3FrameInterpolatorCore <MTL4FXFrameInterpolator>
@end

@implementation GarnetFSR3MTL4FrameInterpolator
- (void)encodeToCommandBuffer:(id<MTL4CommandBuffer>)commandBuffer {
    [self rdna4EncodeCommand:commandBuffer];
}
@end
#endif

typedef BOOL (*GarnetFXSupports)(id, SEL, id<MTLDevice>);
typedef id (*GarnetFXFactory)(id, SEL, id<MTLDevice>) __attribute__((ns_returns_retained));
static GarnetFXSupports garnet_fx_temporal_supports, garnet_fx_interpolation_supports, garnet_fx_denoised_supports;
static GarnetFXFactory garnet_fx_temporal_factory, garnet_fx_interpolation_factory, garnet_fx_denoised_factory;

static BOOL garnet_fx_temporal_support(id descriptor, SEL selector, id<MTLDevice> device) {
    return [device isKindOfClass:GarnetDevice.class] ? garnet_fx_available(NO) : garnet_fx_temporal_supports(descriptor, selector, device);
}
static id garnet_fx_temporal_create(id descriptor, SEL selector, id<MTLDevice> device) __attribute__((ns_returns_retained));
static id garnet_fx_temporal_create(id descriptor, SEL selector, id<MTLDevice> device) {
    if (![device isKindOfClass:GarnetDevice.class]) return garnet_fx_temporal_factory(descriptor, selector, device);
    if (@available(macOS 14.4, *)) {
        if (garnet_fx_available(NO)) return [[GarnetFSR3TemporalScaler alloc] initWithDevice:device descriptor:descriptor];
    }
    return nil;
}
static BOOL garnet_fx_interpolation_support(id descriptor, SEL selector, id<MTLDevice> device) {
    return [device isKindOfClass:GarnetDevice.class] ? garnet_fx_available(YES) : garnet_fx_interpolation_supports(descriptor, selector, device);
}
static id garnet_fx_interpolation_create(id descriptor, SEL selector, id<MTLDevice> device) __attribute__((ns_returns_retained));
static id garnet_fx_interpolation_create(id descriptor, SEL selector, id<MTLDevice> device) {
    if (![device isKindOfClass:GarnetDevice.class]) return garnet_fx_interpolation_factory(descriptor, selector, device);
    if (@available(macOS 26.0, *)) {
        if (garnet_fx_available(YES)) return [[GarnetFSR3FrameInterpolator alloc] initWithDevice:device descriptor:descriptor];
    }
    return nil;
}
static BOOL garnet_fx_denoised_support(id descriptor, SEL selector, id<MTLDevice> device) {
    return [device isKindOfClass:GarnetDevice.class] ? NO : garnet_fx_denoised_supports(descriptor, selector, device);
}
static id garnet_fx_denoised_create(id descriptor, SEL selector, id<MTLDevice> device) __attribute__((ns_returns_retained));
static id garnet_fx_denoised_create(id descriptor, SEL selector, id<MTLDevice> device) {
    return [device isKindOfClass:GarnetDevice.class] ? nil : garnet_fx_denoised_factory(descriptor, selector, device);
}

#if GARNET_HAS_MTL4FX
typedef id (*GarnetFXMTL4Factory)(id, SEL, id<MTLDevice>, id) __attribute__((ns_returns_retained));
static GarnetFXSupports garnet_fx_mtl4_temporal_supports, garnet_fx_mtl4_interpolation_supports, garnet_fx_mtl4_denoised_supports;
static GarnetFXMTL4Factory garnet_fx_mtl4_temporal_factory, garnet_fx_mtl4_interpolation_factory, garnet_fx_mtl4_denoised_factory;

static BOOL garnet_fx_mtl4_ready(id<MTLDevice> device, BOOL interpolation) {
    return [device supportsFamily:(MTLGPUFamily)RDNA4G_FAMILY_METAL4] && garnet_fx_available(interpolation);
}
static BOOL garnet_fx_compiler_valid(id<MTLDevice> device, id compiler) API_AVAILABLE(macos(26.0)) {
    return compiler && [compiler respondsToSelector:@selector(device)] &&
        [(id<MTL4Compiler>)compiler device] == device;
}
static BOOL garnet_fx_mtl4_temporal_support(id descriptor, SEL selector, id<MTLDevice> device) {
    return [device isKindOfClass:GarnetDevice.class] ? garnet_fx_mtl4_ready(device, NO) :
        garnet_fx_mtl4_temporal_supports(descriptor, selector, device);
}
static id garnet_fx_mtl4_temporal_create(id descriptor, SEL selector, id<MTLDevice> device, id compiler) __attribute__((ns_returns_retained));
static id garnet_fx_mtl4_temporal_create(id descriptor, SEL selector, id<MTLDevice> device, id compiler) {
    if (![device isKindOfClass:GarnetDevice.class]) return garnet_fx_mtl4_temporal_factory(descriptor, selector, device, compiler);
    if (@available(macOS 26.0, *)) {
        if (garnet_fx_mtl4_ready(device, NO) && garnet_fx_compiler_valid(device, compiler))
            return [[GarnetFSR3MTL4TemporalScaler alloc] initWithDevice:device descriptor:descriptor];
    }
    return nil;
}
static BOOL garnet_fx_mtl4_interpolation_support(id descriptor, SEL selector, id<MTLDevice> device) {
    return [device isKindOfClass:GarnetDevice.class] ? garnet_fx_mtl4_ready(device, YES) :
        garnet_fx_mtl4_interpolation_supports(descriptor, selector, device);
}
static id garnet_fx_mtl4_interpolation_create(id descriptor, SEL selector, id<MTLDevice> device, id compiler) __attribute__((ns_returns_retained));
static id garnet_fx_mtl4_interpolation_create(id descriptor, SEL selector, id<MTLDevice> device, id compiler) {
    if (![device isKindOfClass:GarnetDevice.class]) return garnet_fx_mtl4_interpolation_factory(descriptor, selector, device, compiler);
    if (@available(macOS 26.0, *)) {
        if (garnet_fx_mtl4_ready(device, YES) && garnet_fx_compiler_valid(device, compiler))
            return [[GarnetFSR3MTL4FrameInterpolator alloc] initWithDevice:device descriptor:descriptor];
    }
    return nil;
}
static BOOL garnet_fx_mtl4_denoised_support(id descriptor, SEL selector, id<MTLDevice> device) {
    return [device isKindOfClass:GarnetDevice.class] ? NO : garnet_fx_mtl4_denoised_supports(descriptor, selector, device);
}
static id garnet_fx_mtl4_denoised_create(id descriptor, SEL selector, id<MTLDevice> device, id compiler) __attribute__((ns_returns_retained));
static id garnet_fx_mtl4_denoised_create(id descriptor, SEL selector, id<MTLDevice> device, id compiler) {
    return [device isKindOfClass:GarnetDevice.class] ? nil : garnet_fx_mtl4_denoised_factory(descriptor, selector, device, compiler);
}
static void garnet_fx_hook_mtl4(const char *name, const char *factory, GarnetFXSupports support_hook, GarnetFXMTL4Factory factory_hook,
                                GarnetFXSupports *support_original, GarnetFXMTL4Factory *factory_original) {
    Class descriptor = objc_lookUpClass(name);
    Method support_method = class_getClassMethod(descriptor, sel_registerName("supportsMetal4FX:"));
    Method factory_method = class_getInstanceMethod(descriptor, sel_registerName(factory));
    if (!support_method || !factory_method) return;
    SEL support_selector = method_getName(support_method);
    SEL factory_selector = method_getName(factory_method);
    *support_original = (GarnetFXSupports)method_getImplementation(support_method);
    *factory_original = (GarnetFXMTL4Factory)method_getImplementation(factory_method);
    class_replaceMethod(object_getClass(descriptor), support_selector, (IMP)support_hook, method_getTypeEncoding(support_method));
    class_replaceMethod(descriptor, factory_selector, (IMP)factory_hook, method_getTypeEncoding(factory_method));
}
#endif

static void garnet_fx_hook(const char *name, const char *factory, GarnetFXSupports support_hook, GarnetFXFactory factory_hook,
                           GarnetFXSupports *support_original, GarnetFXFactory *factory_original) {
    Class descriptor = objc_lookUpClass(name);
    Method support_method = class_getClassMethod(descriptor, sel_registerName("supportsDevice:"));
    Method factory_method = class_getInstanceMethod(descriptor, sel_registerName(factory));
    if (!support_method || !factory_method) return;
    SEL support_selector = method_getName(support_method);
    SEL factory_selector = method_getName(factory_method);
    *support_original = (GarnetFXSupports)method_getImplementation(support_method);
    *factory_original = (GarnetFXFactory)method_getImplementation(factory_method);
    class_replaceMethod(object_getClass(descriptor), support_selector, (IMP)support_hook, method_getTypeEncoding(support_method));
    class_replaceMethod(descriptor, factory_selector, (IMP)factory_hook, method_getTypeEncoding(factory_method));
}

GARNET_INTERNAL void garnet_metalfx_install(void) {
    const rdna4g_metalfx_mode mode = rdna4g_metalfx_route(
        rdna4_is_ws(), getenv("GARNET_METALFX_BACKEND"), getenv("GARNET_METALFX_FRAMEGEN"));
    if (mode == RDNA4G_METALFX_OFF) return;
    const BOOL hookTemporal = mode == RDNA4G_METALFX_AUTO || mode == RDNA4G_METALFX_FSR3 || mode == RDNA4G_METALFX_FSR4;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (!dlopen("/System/Library/Frameworks/MetalFX.framework/MetalFX", RTLD_LOCAL | RTLD_NOW)) return;
        if (@available(macOS 14.4, *)) {
            if (hookTemporal)
                garnet_fx_hook("MTLFXTemporalScalerDescriptor", "newTemporalScalerWithDevice:", garnet_fx_temporal_support,
                    garnet_fx_temporal_create, &garnet_fx_temporal_supports, &garnet_fx_temporal_factory);
        }
        if (@available(macOS 26.0, *)) {
            garnet_fx_hook("MTLFXFrameInterpolatorDescriptor", "newFrameInterpolatorWithDevice:", garnet_fx_interpolation_support,
                garnet_fx_interpolation_create, &garnet_fx_interpolation_supports, &garnet_fx_interpolation_factory);
            if (hookTemporal)
                garnet_fx_hook("MTLFXTemporalDenoisedScalerDescriptor", "newTemporalDenoisedScalerWithDevice:", garnet_fx_denoised_support,
                    garnet_fx_denoised_create, &garnet_fx_denoised_supports, &garnet_fx_denoised_factory);
#if GARNET_HAS_MTL4FX
            if (hookTemporal)
                garnet_fx_hook_mtl4("MTLFXTemporalScalerDescriptor", "newTemporalScalerWithDevice:compiler:",
                    garnet_fx_mtl4_temporal_support, garnet_fx_mtl4_temporal_create,
                    &garnet_fx_mtl4_temporal_supports, &garnet_fx_mtl4_temporal_factory);
            garnet_fx_hook_mtl4("MTLFXFrameInterpolatorDescriptor", "newFrameInterpolatorWithDevice:compiler:",
                garnet_fx_mtl4_interpolation_support, garnet_fx_mtl4_interpolation_create,
                &garnet_fx_mtl4_interpolation_supports, &garnet_fx_mtl4_interpolation_factory);
            if (hookTemporal)
                garnet_fx_hook_mtl4("MTLFXTemporalDenoisedScalerDescriptor", "newTemporalDenoisedScalerWithDevice:compiler:",
                    garnet_fx_mtl4_denoised_support, garnet_fx_mtl4_denoised_create,
                    &garnet_fx_mtl4_denoised_supports, &garnet_fx_mtl4_denoised_factory);
#endif
        }
    });
}
