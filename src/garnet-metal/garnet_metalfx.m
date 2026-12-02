#include "garnet_metal_internal.h"
#include "garnet_fsr3_metal.h"

#include <mach/mach_time.h>
#import <simd/simd.h>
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

static VkFormat garnet_fx_vk_color_format(MTLPixelFormat format, BOOL *isHdrOut, uint32_t *transferOut) {
    BOOL hdr = NO;
    uint32_t transfer = GARNET_FX_TRANSFER_LINEAR_HDR;
    VkFormat vk = VK_FORMAT_UNDEFINED;
    switch (format) {
    case MTLPixelFormatRGBA16Float:
        vk = VK_FORMAT_R16G16B16A16_SFLOAT; hdr = YES; transfer = GARNET_FX_TRANSFER_LINEAR_HDR; break;
    case MTLPixelFormatRG11B10Float:
        vk = VK_FORMAT_B10G11R11_UFLOAT_PACK32; hdr = YES; transfer = GARNET_FX_TRANSFER_LINEAR_HDR; break;
    case MTLPixelFormatRGB10A2Unorm:
        vk = VK_FORMAT_A2B10G10R10_UNORM_PACK32; hdr = NO; transfer = GARNET_FX_TRANSFER_LINEAR_HDR; break;
    case MTLPixelFormatBGR10A2Unorm:
        vk = VK_FORMAT_A2R10G10B10_UNORM_PACK32; hdr = NO; transfer = GARNET_FX_TRANSFER_LINEAR_HDR; break;
    case MTLPixelFormatRGBA8Unorm:
        vk = VK_FORMAT_R8G8B8A8_UNORM; hdr = NO; transfer = GARNET_FX_TRANSFER_LINEAR_HDR; break;
    case MTLPixelFormatBGRA8Unorm:
        vk = VK_FORMAT_B8G8R8A8_UNORM; hdr = NO; transfer = GARNET_FX_TRANSFER_LINEAR_HDR; break;
    case MTLPixelFormatRGBA8Unorm_sRGB:
        vk = VK_FORMAT_R8G8B8A8_SRGB; hdr = NO; transfer = GARNET_FX_TRANSFER_SRGB; break;
    case MTLPixelFormatBGRA8Unorm_sRGB:
        vk = VK_FORMAT_B8G8R8A8_SRGB; hdr = NO; transfer = GARNET_FX_TRANSFER_SRGB; break;
    default:
        break;
    }
    if (isHdrOut) *isHdrOut = hdr;
    if (transferOut) *transferOut = transfer;
    return vk;
}

static uint32_t garnet_fx_quality_hint(NSUInteger inputW, NSUInteger inputH, NSUInteger outputW, NSUInteger outputH) {
    if (!inputW || !inputH || !outputW || !outputH) return GARNET_FX_QUALITY_AUTO;
    const float rx = (float)outputW / (float)inputW;
    const float ry = (float)outputH / (float)inputH;
    const float ratio = rx > ry ? rx : ry;
    if (ratio <= 1.05f) return GARNET_FX_QUALITY_NATIVE_AA;
    if (ratio <= 1.60f) return GARNET_FX_QUALITY_QUALITY;
    if (ratio <= 1.85f) return GARNET_FX_QUALITY_BALANCED;
    if (ratio <= 2.40f) return GARNET_FX_QUALITY_PERFORMANCE;
    return GARNET_FX_QUALITY_ULTRA_PERFORMANCE;
}

static float garnet_fx_measure_delta_ms(uint64_t *lastTicks, BOOL reset) {
    const uint64_t now = mach_absolute_time();
    const uint64_t prev = *lastTicks;
    *lastTicks = now;
    if (reset || !prev || now <= prev) return 16.667f;
    static mach_timebase_info_data_t tb;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ mach_timebase_info(&tb); });
    if (!tb.denom) return 16.667f;
    const double ns = (double)(now - prev) * ((double)tb.numer / (double)tb.denom);
    float ms = (float)(ns / 1.0e6);
    if (ms < 1.0f) ms = 1.0f;
    if (ms > 250.0f) ms = 250.0f;
    return ms;
}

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
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLFXTemporalScalerDescriptor *)desc metal4:(BOOL)metal4;
- (MTLTextureUsage)reactiveTextureUsage;
- (void)rdna4EncodeCommand:(id)commandBuffer;
@end

@implementation GarnetFSR3TemporalScalerCore {
    BOOL _dynamicInput, _autoExposure;
    float _inputContentMinScale, _inputContentMaxScale;
    MTLPixelFormat _reactiveMaskTextureFormat;
    VkFormat _outputVkFormat;
    uint32_t _colorTransfer;
    uint64_t _lastTicks;
    uint64_t _frameId;
}
@synthesize inputContentMinScale = _inputContentMinScale;
@synthesize inputContentMaxScale = _inputContentMaxScale;
@synthesize reactiveMaskTextureFormat = _reactiveMaskTextureFormat;
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLFXTemporalScalerDescriptor *)desc metal4:(BOOL)metal4 {
    BOOL colorHdr = NO;
    uint32_t colorTransfer = GARNET_FX_TRANSFER_LINEAR_HDR;
    const VkFormat colorVk = garnet_fx_vk_color_format(desc.colorTextureFormat, &colorHdr, &colorTransfer);
    const VkFormat outputVk = garnet_fx_vk_color_format(desc.outputTextureFormat, NULL, NULL);
    if (!garnet_fx_dimensions(desc.inputWidth, desc.inputHeight, desc.outputWidth, desc.outputHeight) ||
        !garnet_fx_depth_motion(desc.depthTextureFormat, desc.motionTextureFormat) ||
        colorVk == VK_FORMAT_UNDEFINED || outputVk == VK_FORMAT_UNDEFINED ||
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
    _outputVkFormat = outputVk;
    _colorTransfer = colorTransfer;
    uint32_t effectFlags = 0u;
    if (_dynamicInput) effectFlags |= GARNET_FX_EFFECT_DYNAMIC_RESOLUTION;
    if (colorTransfer == GARNET_FX_TRANSFER_SRGB) effectFlags |= GARNET_FX_EFFECT_NON_LINEAR_COLORSPACE;
    if (metal4) effectFlags |= GARNET_FX_EFFECT_METAL4_TIMELINE;
    const garnet_fsr3_effect_config config = {{(uint32_t)self.inputWidth, (uint32_t)self.inputHeight},
        {(uint32_t)self.outputWidth, (uint32_t)self.outputHeight}, false, (bool)colorHdr, (bool)_autoExposure};
    const garnet_fx_effect_desc_t provider = {
        .input_extent = config.max_render,
        .output_extent = config.display,
        .color_format = colorVk,
        .depth_format = self.depthTextureFormat == MTLPixelFormatDepth32Float ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R32_SFLOAT,
        .motion_format = VK_FORMAT_R16G16_SFLOAT,
        .output_format = outputVk,
        .reactive_mask_format = desc.isReactiveMaskTextureEnabled ? VK_FORMAT_R8_UNORM : VK_FORMAT_UNDEFINED,
        .hdr = config.hdr,
        .auto_exposure = config.auto_exposure,
        .struct_size = (uint32_t)sizeof(garnet_fx_effect_desc_t),
        .effect_flags = effectFlags,
        .color_transfer = colorTransfer,
        .quality_hint = garnet_fx_quality_hint(self.inputWidth, self.inputHeight, self.outputWidth, self.outputHeight),
        .exposure_format = _autoExposure ? VK_FORMAT_UNDEFINED : VK_FORMAT_R16_SFLOAT,
        .min_input_scale = _inputContentMinScale,
        .max_input_scale = _inputContentMaxScale,
    };
    self.context = [[GarnetFSR3Context alloc] initWithDevice:device config:config descriptor:provider
                                               interpolation:NO pairedScalerContext:nil];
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
        {self.outputTexture, _outputVkFormat}, {self.reactiveMaskTexture, 0}, {exposure, 0}};
    const float deltaMs = garnet_fx_measure_delta_ms(&_lastTicks, self.reset);
    const garnet_fsr3_frame frame = {.render_size = {(uint32_t)self.inputContentWidth, (uint32_t)self.inputContentHeight},
        .jitter = {self.jitterOffsetX, self.jitterOffsetY}, .motion_scale = {self.motionVectorScaleX, self.motionVectorScaleY},
        .time_delta_ms = deltaMs, .near_plane = 0.1f, .far_plane = 1000.0f, .vertical_fov = 1.0f, .reset = self.reset};
    GarnetFXFrameExtra extra = {
        .frame_id = _frameId++,
        .dispatch_flags = (_colorTransfer == GARNET_FX_TRANSFER_SRGB) ? GARNET_FX_DISPATCH_NON_LINEAR_SRGB : 0u,
        .aspect_ratio = (float)self.inputContentWidth / (float)self.inputContentHeight,
        .view_space_to_meters = 1.0f,
        .interpolation_rect = {{0, 0}, {(uint32_t)self.outputWidth, (uint32_t)self.outputHeight}},
    };
    const simd_float4x4 ident = matrix_identity_float4x4;
    memcpy(extra.view_to_clip, &ident, sizeof(extra.view_to_clip));
    memcpy(extra.world_to_view, &ident, sizeof(extra.world_to_view));
    garnet_fx_record_result(command, [self.context encode:command bindings:bindings fence:self.fence frame:frame
                                                    extra:&extra reversedDepth:self.isDepthReversed preExposure:self.preExposure]);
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
@property (nonatomic) simd_float4x4 viewToClipMatrix, worldToViewMatrix;
@property (nonatomic) BOOL shouldResetHistory;
@property (nonatomic, readonly) MTLPixelFormat uiTextureFormat;
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLFXFrameInterpolatorDescriptor *)desc metal4:(BOOL)metal4;
- (MTLTextureUsage)uiTextureUsage;
- (void)rdna4EncodeCommand:(id)commandBuffer;
@end

@implementation GarnetFSR3FrameInterpolatorCore {
    MTLPixelFormat _uiTextureFormat;
    VkFormat _outputVkFormat;
    uint32_t _colorTransfer;
    GarnetFSR3TemporalScalerCore *_pairedScaler;
    uint64_t _frameId;
}
@synthesize uiTextureFormat = _uiTextureFormat;
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLFXFrameInterpolatorDescriptor *)desc metal4:(BOOL)metal4 {
    BOOL colorHdr = NO;
    uint32_t colorTransfer = GARNET_FX_TRANSFER_LINEAR_HDR;
    const VkFormat colorVk = garnet_fx_vk_color_format(desc.colorTextureFormat, &colorHdr, &colorTransfer);
    const VkFormat outputVk = garnet_fx_vk_color_format(desc.outputTextureFormat, NULL, NULL);
    const VkFormat uiVk = desc.uiTextureFormat == MTLPixelFormatInvalid
        ? VK_FORMAT_UNDEFINED : garnet_fx_vk_color_format(desc.uiTextureFormat, NULL, NULL);
    if (!garnet_fx_dimensions(desc.inputWidth, desc.inputHeight, desc.outputWidth, desc.outputHeight) ||
        !garnet_fx_depth_motion(desc.depthTextureFormat, desc.motionTextureFormat) ||
        colorVk == VK_FORMAT_UNDEFINED || outputVk == VK_FORMAT_UNDEFINED ||
        (desc.uiTextureFormat != MTLPixelFormatInvalid && uiVk == VK_FORMAT_UNDEFINED)) return nil;
    GarnetFSR3TemporalScalerCore *pairedScaler = nil;
    if (desc.scaler) {
        if (![desc.scaler isKindOfClass:GarnetFSR3TemporalScalerCore.class]) return nil;
        GarnetFSR3TemporalScalerCore *candidate = (GarnetFSR3TemporalScalerCore *)desc.scaler;
        if (candidate.device != device ||
            candidate.outputWidth != desc.outputWidth ||
            candidate.outputHeight != desc.outputHeight ||
            candidate.outputTextureFormat != desc.colorTextureFormat)
            return nil;
        pairedScaler = candidate;
    }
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
    _outputVkFormat = outputVk;
    _colorTransfer = colorTransfer;
    _pairedScaler = pairedScaler;
    self.motionVectorScaleX = self.motionVectorScaleY = 1.0f;
    self.deltaTime = 1.0f / 60.0f;
    self.nearPlane = 0.1f;
    self.farPlane = 1000.0f;
    self.fieldOfView = 60.0f;
    self.aspectRatio = (float)self.inputWidth / (float)self.inputHeight;
    self.viewToClipMatrix = matrix_identity_float4x4;
    self.worldToViewMatrix = matrix_identity_float4x4;
    uint32_t effectFlags = 0u;
    if (colorTransfer == GARNET_FX_TRANSFER_SRGB) effectFlags |= GARNET_FX_EFFECT_NON_LINEAR_COLORSPACE;
    if (metal4) effectFlags |= GARNET_FX_EFFECT_METAL4_TIMELINE;
    const garnet_fsr3_effect_config config = {{(uint32_t)self.inputWidth, (uint32_t)self.inputHeight},
        {(uint32_t)self.outputWidth, (uint32_t)self.outputHeight}, false, (bool)colorHdr, false};
    const garnet_fx_effect_desc_t provider = {
        .input_extent = config.max_render,
        .output_extent = config.display,
        .color_format = colorVk,
        .output_format = outputVk,
        .depth_format = self.depthTextureFormat == MTLPixelFormatDepth32Float ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R32_SFLOAT,
        .motion_format = VK_FORMAT_R16G16_SFLOAT,
        .ui_format = uiVk,
        .hdr = config.hdr,
        .struct_size = (uint32_t)sizeof(garnet_fx_effect_desc_t),
        .effect_flags = effectFlags,
        .color_transfer = colorTransfer,
        .quality_hint = garnet_fx_quality_hint(self.inputWidth, self.inputHeight, self.outputWidth, self.outputHeight),
        .min_input_scale = 1.0f,
        .max_input_scale = 1.0f,
    };
    self.context = [[GarnetFSR3Context alloc] initWithDevice:device config:config descriptor:provider
                                               interpolation:YES pairedScalerContext:pairedScaler.context];
    return self.context ? self : nil;
}
- (MTLTextureUsage)uiTextureUsage { return MTLTextureUsageShaderRead; }
- (void)rdna4EncodeCommand:(id)commandBuffer {
    RDNA4CommandBuffer *command = [self rdna4Command:commandBuffer];
    id<MTLTexture> color = self.colorTexture ?: _pairedScaler.outputTexture;
    id<MTLTexture> previous = self.prevColorTexture ?: (self.shouldResetHistory ? color : nil);
    if (![self rdna4TexturesMatch] || (self.isUITextureComposited && !self.uiTexture) ||
        (self.uiTexture && !garnet_fx_texture_matches(self.uiTexture, self.uiTextureFormat, self.outputWidth, self.outputHeight)) ||
        !garnet_fx_texture_matches(color, self.colorTextureFormat, self.outputWidth, self.outputHeight) ||
        !garnet_fx_texture_matches(previous, self.colorTextureFormat, self.outputWidth, self.outputHeight)) {
        [command rdna4Fail:@"Invalid FSR frame interpolator inputs"];
        return;
    }
    const GarnetFXImageBinding bindings[] = {{color, 0}, {self.depthTexture, 0}, {self.motionTexture, 0},
        {self.outputTexture, _outputVkFormat}, {previous, 0}, {self.uiTexture, 0}};
    const garnet_fsr3_frame frame = {.render_size = {(uint32_t)self.inputWidth, (uint32_t)self.inputHeight},
        .jitter = {self.jitterOffsetX, self.jitterOffsetY}, .motion_scale = {self.motionVectorScaleX, self.motionVectorScaleY},
        .time_delta_ms = self.deltaTime * 1000.0f, .near_plane = self.nearPlane, .far_plane = self.farPlane,
        .vertical_fov = self.fieldOfView * (3.14159265358979323846f / 180.0f), .reset = self.shouldResetHistory,
        .ui_already_composited = self.isUITextureComposited};
    GarnetFXFrameExtra extra = {
        .frame_id = _frameId++,
        .dispatch_flags = (_colorTransfer == GARNET_FX_TRANSFER_SRGB) ? GARNET_FX_DISPATCH_NON_LINEAR_SRGB : 0u,
        .aspect_ratio = self.aspectRatio > 0.0f ? self.aspectRatio : ((float)self.inputWidth / (float)self.inputHeight),
        .view_space_to_meters = 1.0f,
        .interpolation_rect = {{0, 0}, {(uint32_t)self.outputWidth, (uint32_t)self.outputHeight}},
    };
    const simd_float4x4 v2c = self.viewToClipMatrix;
    const simd_float4x4 w2v = self.worldToViewMatrix;
    memcpy(extra.view_to_clip, &v2c, sizeof(extra.view_to_clip));
    memcpy(extra.world_to_view, &w2v, sizeof(extra.world_to_view));
    garnet_fx_record_result(command, [self.context encode:command bindings:bindings fence:self.fence frame:frame
                                                    extra:&extra reversedDepth:self.isDepthReversed preExposure:1.0f]);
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
        if (garnet_fx_available(NO)) return [[GarnetFSR3TemporalScaler alloc] initWithDevice:device descriptor:descriptor metal4:NO];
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
        if (garnet_fx_available(YES)) return [[GarnetFSR3FrameInterpolator alloc] initWithDevice:device descriptor:descriptor metal4:NO];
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
            return [[GarnetFSR3MTL4TemporalScaler alloc] initWithDevice:device descriptor:descriptor metal4:YES];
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
            return [[GarnetFSR3MTL4FrameInterpolator alloc] initWithDevice:device descriptor:descriptor metal4:YES];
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
    const BOOL hookTemporal = mode == RDNA4G_METALFX_AUTO || mode == RDNA4G_METALFX_FSR3 ||
        mode == RDNA4G_METALFX_FSR4 || mode == RDNA4G_METALFX_MLFG;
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
