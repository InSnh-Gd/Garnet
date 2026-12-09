#pragma once

#include "garnet_va_gva_bridge.h"

struct garnet_avd_headers {
    size_t length[3];
    uint8_t bytes[8192];
};

bool garnet_avd_hevc_headers(const void *codecParams, uint32_t width, uint32_t height,
                             uint32_t depth, struct garnet_avd_headers *headers);

bool garnet_avd_avc_headers(const void *codecParams, uint32_t width, uint32_t height,
                            struct garnet_avd_headers *headers);
