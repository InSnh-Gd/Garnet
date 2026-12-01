#include "garnet_vt_rate.h"

#include <VideoToolbox/VideoToolbox.h>

static bool read_boolean(CFDictionaryRef dictionary, CFStringRef key, bool *value) {
    const CFTypeRef object = dictionary ? CFDictionaryGetValue(dictionary, key) : NULL;
    if (!object) return true;
    if (CFGetTypeID(object) != CFBooleanGetTypeID()) return false;
    *value = CFBooleanGetValue(object);
    return true;
}

VkResult garnet_vt_rate_from_properties(CFDictionaryRef properties, CFDictionaryRef specification, CMTime frameDuration,
                                        const VkVideoEncodeCapabilitiesKHR *capabilities,
                                        struct garnet_vt_rate_control *control, bool *allowReordering) {
    *control = (struct garnet_vt_rate_control){0};
    *allowReordering = false;
    struct garnet_vt_rate_request request = {0};
    bool reorder = true;
    if (!read_boolean(properties, kVTCompressionPropertyKey_RealTime, &request.realTime) ||
        !read_boolean(properties, kVTCompressionPropertyKey_AllowFrameReordering, &reorder) ||
        !read_boolean(specification, kVTVideoEncoderSpecification_EnableLowLatencyRateControl, &request.lowLatency))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    const CFTypeRef cbr = properties ? CFDictionaryGetValue(properties, CFSTR("ConstantBitRate")) : NULL;
    if (cbr) {
        int64_t bitrate = 0;
        if (CFGetTypeID(cbr) != CFNumberGetTypeID() || CFNumberIsFloatType(cbr) ||
            !CFNumberGetValue(cbr, kCFNumberSInt64Type, &bitrate) || bitrate <= 0)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        request.averageBitrate = (uint64_t)bitrate;
        request.maximumBitrate = (uint64_t)bitrate;
        request.constantBitrate = true;
    } else {
        const CFTypeRef average = properties ? CFDictionaryGetValue(properties, kVTCompressionPropertyKey_AverageBitRate) : NULL;
        if (average) {
            int64_t bitrate = 0;
            if (CFGetTypeID(average) != CFNumberGetTypeID() || CFNumberIsFloatType(average) ||
                !CFNumberGetValue(average, kCFNumberSInt64Type, &bitrate) || bitrate <= 0)
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            request.averageBitrate = (uint64_t)bitrate;
        }
        const CFTypeRef limits = properties ? CFDictionaryGetValue(properties, kVTCompressionPropertyKey_DataRateLimits) : NULL;
        if (limits) {
            if (CFGetTypeID(limits) != CFArrayGetTypeID()) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            const CFIndex count = CFArrayGetCount(limits);
            if (count > 4 || count % 2) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            for (CFIndex index = 0; index < count; index += 2) {
                const CFTypeRef size = CFArrayGetValueAtIndex(limits, index);
                const CFTypeRef duration = CFArrayGetValueAtIndex(limits, index + 1);
                double bytes = 0, seconds = 0;
                if (CFGetTypeID(size) != CFNumberGetTypeID() || CFGetTypeID(duration) != CFNumberGetTypeID() ||
                    !CFNumberGetValue(size, kCFNumberDoubleType, &bytes) || !CFNumberGetValue(duration, kCFNumberDoubleType, &seconds))
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                const double milliseconds = seconds * 1000;
                if (!(milliseconds >= 1 && milliseconds <= UINT32_MAX)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                const double bitsPerSecond = bytes * 8 / seconds;
                if (!(bitsPerSecond >= 1 && bitsPerSecond < 0x1p64)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                const uint64_t peak = (uint64_t)bitsPerSecond;
                if (!request.maximumBitrate || peak < request.maximumBitrate) request.maximumBitrate = peak;
                if (!request.peakWindowMs || milliseconds < request.peakWindowMs) request.peakWindowMs = (uint32_t)milliseconds;
            }
            if (!request.averageBitrate) request.averageBitrate = request.maximumBitrate - request.maximumBitrate / 4;
        }
    }
    if (CMTIME_IS_NUMERIC(frameDuration) && frameDuration.timescale > 0 &&
        frameDuration.value > 0 && frameDuration.value <= UINT32_MAX) {
        request.frameRate.numerator = frameDuration.timescale;
        request.frameRate.denominator = (uint32_t)frameDuration.value;
    }
    const VkResult result = garnet_vt_init_rate_control(control, &request, capabilities);
    if (result == VK_SUCCESS) *allowReordering = reorder && !request.lowLatency;
    return result;
}
