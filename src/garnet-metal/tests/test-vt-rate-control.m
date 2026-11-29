#import <Foundation/Foundation.h>

#include <assert.h>
#include "../../garnet-vt/garnet_vt_session.c"
#include "../../garnet-vt/garnet_vt_rate.c"

int main(void) {
    @autoreleasepool {
        const VkVideoEncodeCapabilitiesKHR capabilities = {
            .maxBitrate = 30000000, .maxRateControlLayers = 1,
            .rateControlModes = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR |
                                VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR | VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR,
        };
        struct garnet_vt_rate_control control;
        bool reorder;
        const CMTime duration = CMTimeMake(1001, 60000);
        NSDictionary *properties = @{
            (__bridge NSString *)kVTCompressionPropertyKey_AverageBitRate: @4000000,
            (__bridge NSString *)kVTCompressionPropertyKey_DataRateLimits: @[@1000000, @1.0, @250000, @0.5],
            (__bridge NSString *)kVTCompressionPropertyKey_AllowFrameReordering: @NO,
        };
        assert(garnet_vt_rate_from_properties((__bridge CFDictionaryRef)properties, NULL, duration, &capabilities,
                                              &control, &reorder) == VK_SUCCESS);
        assert(!reorder && control.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR &&
               control.layer.maxBitrate == 4000000 && control.info.virtualBufferSizeInMs == 500);
        NSDictionary *specification = @{ (__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl: @YES };
        NSDictionary *capped = @{
            (__bridge NSString *)kVTCompressionPropertyKey_AverageBitRate: @4000000,
            (__bridge NSString *)kVTCompressionPropertyKey_DataRateLimits: @[@1000000, @1.0],
        };
        assert(garnet_vt_rate_from_properties((__bridge CFDictionaryRef)capped, (__bridge CFDictionaryRef)specification,
                                              duration, &capabilities, &control, &reorder) == VK_SUCCESS);
        assert(!reorder && control.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR &&
               control.layer.frameRateNumerator == 60000 && control.layer.frameRateDenominator == 1001 &&
               control.layer.maxBitrate == 8000000 && control.info.virtualBufferSizeInMs == 17);
        assert(garnet_vt_rate_from_properties(NULL, NULL, kCMTimeInvalid, &capabilities, &control, &reorder) == VK_SUCCESS);
        assert(reorder && control.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR);
        NSDictionary *invalid = @{ (__bridge NSString *)kVTCompressionPropertyKey_DataRateLimits: @[@100000, @0.0] };
        assert(garnet_vt_rate_from_properties((__bridge CFDictionaryRef)invalid, NULL, duration, &capabilities,
                                              &control, &reorder) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
        puts("PASS VideoToolbox rate-control property mapping");
    }
    return 0;
}
