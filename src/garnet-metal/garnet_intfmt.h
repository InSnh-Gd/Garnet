/*
 * garnet_intfmt.h - Clean-room compatibility shim delegating to core/gm_texture_format.h.
 */
#ifndef GARNET_INTFMT_H
#define GARNET_INTFMT_H

#include "core/gm_texture_format.h"

static inline int rdna4if_clear_color(uint32_t mtl_fmt, const double rgba[4], VkClearColorValue *out) {
    return gm_intfmt_clear_value(mtl_fmt, rgba, out) ? 1 : 0;
}

static inline uint32_t rdna4if_write_mask(uint32_t mtl_mask, uint8_t channels) {
    return gm_intfmt_write_mask(mtl_mask, channels);
}

#endif /* GARNET_INTFMT_H */
