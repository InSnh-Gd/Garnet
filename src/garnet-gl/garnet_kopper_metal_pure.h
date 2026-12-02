/*
 * Copyright 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef GARNET_KOPPER_METAL_PURE_H
#define GARNET_KOPPER_METAL_PURE_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum garnet_kopper_present_mode {
    GARNET_PRESENT_IMMEDIATE = 0,
    GARNET_PRESENT_MAILBOX = 1,
    GARNET_PRESENT_FIFO = 2,
};

#define GARNET_PRESENT_BIT(m) (1u << (unsigned)(m))

/* Compute backing pixel dimensions from CoreAnimation layer point bounds and
 * contentsScale, matching platform_macos.m / wsi_metal_layer_size semantics.
 */
static inline void
garnet_kopper_metal_pixel_size(double bounds_w, double bounds_h,
                               double contents_scale,
                               int *out_w, int *out_h)
{
    double scale = (contents_scale > 0.0) ? contents_scale : 1.0;
    int w = (bounds_w > 0.0) ? (int)lround(bounds_w * scale) : 0;
    int h = (bounds_h > 0.0) ? (int)lround(bounds_h * scale) : 0;
    if (bounds_w > 0.0 && w <= 0)
        w = 1;
    if (bounds_h > 0.0 && h <= 0)
        h = 1;
    if (out_w)
        *out_w = w;
    if (out_h)
        *out_h = h;
}

/* Determine whether a macOS EGL window surface should request opaque
 * presentation (VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) matching NSOpenGL.
 */
static inline bool
garnet_kopper_metal_should_present_opaque(bool egl_present_opaque,
                                          const char *garnet_gl_opaque_env,
                                          bool has_window,
                                          bool window_is_opaque)
{
    if (egl_present_opaque)
        return true;
    if (garnet_gl_opaque_env && strcmp(garnet_gl_opaque_env, "0") == 0)
        return false;
    if (has_window && !window_is_opaque)
        return false;
    return true;
}

/* Mirror zink_kopper_set_present_mode_for_interval selection for KOPPER_METAL. */
static inline enum garnet_kopper_present_mode
garnet_kopper_metal_select_present_mode(uint32_t supported_modes_mask,
                                        int swap_interval)
{
    if (swap_interval <= 0) {
        if (supported_modes_mask & GARNET_PRESENT_BIT(GARNET_PRESENT_IMMEDIATE))
            return GARNET_PRESENT_IMMEDIATE;
        if (supported_modes_mask & GARNET_PRESENT_BIT(GARNET_PRESENT_MAILBOX))
            return GARNET_PRESENT_MAILBOX;
    }
    return GARNET_PRESENT_FIFO;
}

/* Verify that Mesa's kopper_vk_surface_create_storage layout can hold
 * VkMetalSurfaceCreateInfoEXT (sType + pNext + flags + pLayer).
 */
typedef struct garnet_kopper_storage_layout {
    uint32_t sType;
    void *pNext;
    intptr_t padding[3];
} garnet_kopper_storage_layout;

typedef struct garnet_vk_metal_surface_ci_layout {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    void *pLayer;
} garnet_vk_metal_surface_ci_layout;

static inline bool
garnet_kopper_metal_storage_fits(void)
{
    return sizeof(garnet_kopper_storage_layout) >=
           sizeof(garnet_vk_metal_surface_ci_layout);
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_KOPPER_METAL_PURE_H */
