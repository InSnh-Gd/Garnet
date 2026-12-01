#include "garnet_vt_rate.h"

#include <VideoToolbox/VideoToolbox.h>

static bool read_boolean(CFDictionaryRef dictionary, CFStringRef key, bool *value) {
    const CFTypeRef object = dictionary ? CFDictionaryGetValue(dictionary, key) : NULL;
    if (!object) return true;
    if (CFGetTypeID(object) != CFBooleanGetTypeID()) return false;
    *value = CFBooleanGetValue(object);
    return true;
}

bool garnet_vt_read_exact_int64(CFTypeRef value, int64_t *out) {
    if (!value || !out || CFGetTypeID(value) != CFNumberGetTypeID()) return false;
    if (!CFNumberIsFloatType(value))
        return CFNumberGetValue(value, kCFNumberSInt64Type, out);
    double floating = 0.0;
    if (!CFNumberGetValue(value, kCFNumberDoubleType, &floating)) return false;
    return garnet_vt_double_to_exact_int64(floating, out);
}

bool garnet_vt_validate_data_rate_limits(CFTypeRef limits, uint64_t *maxBitrateOut, uint32_t *peakWindowMsOut) {
    if (!limits || CFGetTypeID(limits) != CFArrayGetTypeID()) return false;
    const CFIndex count = CFArrayGetCount(limits);
    if (count < 2 || count > 4 || (count % 2) != 0) return false;
    uint64_t maxBitrate = 0;
    uint32_t peakWindowMs = 0;
    for (CFIndex index = 0; index < count; index += 2) {
        const CFTypeRef size = CFArrayGetValueAtIndex(limits, index);
        const CFTypeRef duration = CFArrayGetValueAtIndex(limits, index + 1);
        double bytes = 0.0, seconds = 0.0;
        if (!size || !duration ||
            CFGetTypeID(size) != CFNumberGetTypeID() || CFGetTypeID(duration) != CFNumberGetTypeID() ||
            !CFNumberGetValue(size, kCFNumberDoubleType, &bytes) ||
            !CFNumberGetValue(duration, kCFNumberDoubleType, &seconds))
            return false;
        const double milliseconds = seconds * 1000.0;
        if (!(milliseconds >= 1.0 && milliseconds <= (double)UINT32_MAX)) return false;
        const double bitsPerSecond = bytes * 8.0 / seconds;
        if (!(bitsPerSecond >= 1.0 && bitsPerSecond < 0x1p64)) return false;
        const uint64_t peak = (uint64_t)bitsPerSecond;
        if (!maxBitrate || peak < maxBitrate) maxBitrate = peak;
        if (!peakWindowMs || milliseconds < peakWindowMs) peakWindowMs = (uint32_t)milliseconds;
    }
    if (maxBitrateOut) *maxBitrateOut = maxBitrate;
    if (peakWindowMsOut) *peakWindowMsOut = peakWindowMs;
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
        if (!garnet_vt_read_exact_int64(cbr, &bitrate) || bitrate <= 0)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        request.averageBitrate = (uint64_t)bitrate;
        request.maximumBitrate = (uint64_t)bitrate;
        request.constantBitrate = true;
    } else {
        const CFTypeRef average = properties ? CFDictionaryGetValue(properties, kVTCompressionPropertyKey_AverageBitRate) : NULL;
        if (average) {
            int64_t bitrate = 0;
            if (!garnet_vt_read_exact_int64(average, &bitrate) || bitrate <= 0)
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            request.averageBitrate = (uint64_t)bitrate;
        }
        const CFTypeRef limits = properties ? CFDictionaryGetValue(properties, kVTCompressionPropertyKey_DataRateLimits) : NULL;
        if (limits) {
            if (!garnet_vt_validate_data_rate_limits(limits, &request.maximumBitrate, &request.peakWindowMs))
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (!request.averageBitrate) request.averageBitrate = request.maximumBitrate - request.maximumBitrate / 4;
        }
    }
    if (CMTIME_IS_NUMERIC(frameDuration) && frameDuration.timescale > 0 && frameDuration.value > 0) {
        if (!garnet_vt_frame_rate_from_duration(frameDuration.value, frameDuration.timescale,
                                                &request.frameRate.numerator, &request.frameRate.denominator)) {
            request.frameRate.numerator = 30;
            request.frameRate.denominator = 1;
        }
    }
    const VkResult result = garnet_vt_init_rate_control(control, &request, capabilities);
    if (result == VK_SUCCESS) *allowReordering = reorder && !request.lowLatency;
    return result;
}
