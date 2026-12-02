/* garnet_depth.h - Clean-room compatibility shim delegating to core/gm_texture_format.h. */
#ifndef GARNET_DEPTH_H
#define GARNET_DEPTH_H

#include "core/gm_texture_format.h"

enum {
    RDNA4DP_ASP_DEPTH   = (1u << 0),
    RDNA4DP_ASP_STENCIL = (1u << 1),
};

typedef struct {
    unsigned    aspects;
    const char *why;
} rdna4dp_fmt_t;

static inline int rdna4dp_fmt(unsigned long mtl_pf, rdna4dp_fmt_t *out) {
    if (!out) return 0;
    out->aspects = 0u;
    out->why = NULL;
    if (gm_fmt_is_depth((uint32_t)mtl_pf))   out->aspects |= RDNA4DP_ASP_DEPTH;
    if (gm_fmt_is_stencil((uint32_t)mtl_pf)) out->aspects |= RDNA4DP_ASP_STENCIL;
    if (out->aspects == 0u) {
        out->why = "not a depth/stencil pixel format";
        return 0;
    }
    return 1;
}

static inline uint32_t rdna4dp_view_aspect(unsigned aspects) {
    if (aspects & RDNA4DP_ASP_DEPTH) return VK_IMAGE_ASPECT_DEPTH_BIT;
    if (aspects & RDNA4DP_ASP_STENCIL) return VK_IMAGE_ASPECT_STENCIL_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}

typedef struct {
    uint32_t failOp;
    uint32_t passOp;
    uint32_t depthFailOp;
    uint32_t compareOp;
} rdna4ds_stencil_vk_t;

typedef struct {
    int                  depthTest;
    int                  depthWrite;
    uint32_t             depthCompareOp;
    int                  stencilTest;
    rdna4ds_stencil_vk_t front;
    rdna4ds_stencil_vk_t back;
} rdna4ds_vk_t;

static inline void rdna4ds_decode(uint32_t dk, rdna4ds_vk_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->depthCompareOp = dk & 7u;
    out->depthWrite     = (dk & (1u << 3)) != 0u ? 1 : 0;
    out->depthTest      = (out->depthWrite || out->depthCompareOp != 7u) ? 1 : 0;
    out->stencilTest    = (dk & (1u << 4)) != 0u ? 1 : 0;
    out->front.failOp      = (dk >> 5)  & 7u;
    out->front.passOp      = (dk >> 8)  & 7u;
    out->front.depthFailOp = (dk >> 11) & 7u;
    out->front.compareOp   = (dk >> 14) & 7u;
    out->back.failOp       = (dk >> 17) & 7u;
    out->back.passOp       = (dk >> 20) & 7u;
    out->back.depthFailOp  = (dk >> 23) & 7u;
    out->back.compareOp    = (dk >> 26) & 7u;
}

#endif
