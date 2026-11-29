#pragma once

#include <CoreMedia/CoreMedia.h>
#include "garnet_vt_session.h"

VkResult garnet_vt_rate_from_properties(CFDictionaryRef properties, CFDictionaryRef specification, CMTime frameDuration,
                                        const VkVideoEncodeCapabilitiesKHR *capabilities,
                                        struct garnet_vt_rate_control *control, bool *allowReordering);
