#pragma once

#include <CoreMedia/CoreMedia.h>
#include "garnet_vt_session.h"

bool garnet_vt_read_exact_int64(CFTypeRef value, int64_t *out);
bool garnet_vt_validate_data_rate_limits(CFTypeRef limits, uint64_t *maxBitrateOut, uint32_t *peakWindowMsOut);
VkResult garnet_vt_rate_from_properties(CFDictionaryRef properties, CFDictionaryRef specification, CMTime frameDuration,
                                        const VkVideoEncodeCapabilitiesKHR *capabilities,
                                        struct garnet_vt_rate_control *control, bool *allowReordering);
