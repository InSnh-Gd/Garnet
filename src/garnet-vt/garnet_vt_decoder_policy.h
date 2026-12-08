#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "garnet_vt_import.h"
#include "garnet_vt_pipeline.h"

struct garnet_vt_emit_decision {
    bool shouldEmit;
    int32_t status;
    bool drop;
    bool emitBuffer;
};

/* Decide frame emission for async retirement and flush drains.
 * VideoToolbox waits on its internal frame semaphore until every asynchronous frame
 * is emitted, so invalidated sessions must still emit dropped/error completions. */
static inline struct garnet_vt_emit_decision garnet_vt_decide_decode_emit(
    bool itemValid, bool hasOutput, bool finalized, bool invalidated,
    int32_t itemStatus, bool itemDrop, bool hasBuffer) {
    struct garnet_vt_emit_decision out = {0};
    if (!itemValid || !hasOutput || finalized) return out;
    out.shouldEmit = true;
    if (itemStatus != GARNET_VT_STATUS_OK) {
        out.status = itemStatus;
        out.drop = false;
        out.emitBuffer = false;
    } else if (invalidated) {
        out.status = GARNET_VT_STATUS_OK;
        out.drop = true;
        out.emitBuffer = false;
    } else {
        out.status = GARNET_VT_STATUS_OK;
        out.drop = itemDrop;
        out.emitBuffer = !itemDrop && hasBuffer;
    }
    return out;
}

static inline bool garnet_vt_surface_matches_output(const struct garnet_vt_surface *surface,
                                                    VkFormat expectedFormat,
                                                    VkExtent2D visibleExtent,
                                                    VkExtent2D codedExtent,
                                                    uint32_t bufferFourcc,
                                                    uint32_t expectedFourcc) {
    if (!surface || !surface->id || !surface->base) return false;
    if (surface->layout.format != expectedFormat) return false;
    if (bufferFourcc && expectedFourcc && bufferFourcc != expectedFourcc) return false;
    if (surface->layout.width != visibleExtent.width ||
        surface->layout.height != visibleExtent.height)
        return false;
    if (surface->layout.width > codedExtent.width ||
        surface->layout.height > codedExtent.height)
        return false;
    return true;
}

enum garnet_vt_pixel_source {
    GARNET_VT_PIXEL_SOURCE_NONE = 0,
    GARNET_VT_PIXEL_SOURCE_SESSION_CREATE = 1,
    GARNET_VT_PIXEL_SOURCE_SESSION_POOL = 2,
    GARNET_VT_PIXEL_SOURCE_FALLBACK_POOL = 3,
};

struct garnet_vt_pixel_alloc_ops {
    int32_t (*sessionCreate)(void *ctx, void **outBuffer);
    int32_t (*sessionPoolCreate)(void *ctx, void **outBuffer);
    int32_t (*fallbackPoolCreate)(void *ctx, void **outBuffer);
    bool (*validateBuffer)(void *ctx, void *buffer);
    void (*releaseBuffer)(void *ctx, void *buffer);
};

struct garnet_vt_pixel_alloc_state {
    bool sessionCreateSucceeded;
    bool sessionCreateFailed;
    bool sessionPoolSucceeded;
    bool sessionDisabled;
};

static inline int32_t garnet_vt_select_pixel_buffer(const struct garnet_vt_pixel_alloc_ops *ops,
                                                    void *ctx,
                                                    struct garnet_vt_pixel_alloc_state *allocState,
                                                    void **outBuffer,
                                                    enum garnet_vt_pixel_source *outSource) {
    if (outBuffer) *outBuffer = NULL;
    if (outSource) *outSource = GARNET_VT_PIXEL_SOURCE_NONE;
    if (!ops || !allocState || !outBuffer || !ops->validateBuffer || !ops->releaseBuffer)
        return GARNET_VT_STATUS_PARAMETER;

    if (!allocState->sessionDisabled) {
        if (!allocState->sessionCreateFailed && ops->sessionCreate) {
            void *buf = NULL;
            const int32_t st = ops->sessionCreate(ctx, &buf);
            if (st == GARNET_VT_STATUS_OK && buf) {
                if (ops->validateBuffer(ctx, buf)) {
                    allocState->sessionCreateSucceeded = true;
                    *outBuffer = buf;
                    if (outSource) *outSource = GARNET_VT_PIXEL_SOURCE_SESSION_CREATE;
                    return GARNET_VT_STATUS_OK;
                }
                ops->releaseBuffer(ctx, buf);
                allocState->sessionDisabled = true;
            } else {
                if (buf) ops->releaseBuffer(ctx, buf);
                if (!allocState->sessionCreateSucceeded) allocState->sessionCreateFailed = true;
            }
        }

        if (!allocState->sessionDisabled && ops->sessionPoolCreate) {
            void *buf = NULL;
            const int32_t st = ops->sessionPoolCreate(ctx, &buf);
            if (st == GARNET_VT_STATUS_OK && buf) {
                if (ops->validateBuffer(ctx, buf)) {
                    allocState->sessionPoolSucceeded = true;
                    *outBuffer = buf;
                    if (outSource) *outSource = GARNET_VT_PIXEL_SOURCE_SESSION_POOL;
                    return GARNET_VT_STATUS_OK;
                }
                ops->releaseBuffer(ctx, buf);
                allocState->sessionDisabled = true;
            } else {
                if (buf) ops->releaseBuffer(ctx, buf);
                if (!allocState->sessionPoolSucceeded) allocState->sessionDisabled = true;
            }
        }
    }

    if (!ops->fallbackPoolCreate) return GARNET_VT_STATUS_ALLOC_FAILED;
    void *fallback = NULL;
    const int32_t fbStatus = ops->fallbackPoolCreate(ctx, &fallback);
    if (fbStatus != GARNET_VT_STATUS_OK || !fallback) {
        if (fallback) ops->releaseBuffer(ctx, fallback);
        return GARNET_VT_STATUS_ALLOC_FAILED;
    }
    if (!ops->validateBuffer(ctx, fallback)) {
        ops->releaseBuffer(ctx, fallback);
        return GARNET_VT_STATUS_MALFUNCTION;
    }
    *outBuffer = fallback;
    if (outSource) *outSource = GARNET_VT_PIXEL_SOURCE_FALLBACK_POOL;
    return GARNET_VT_STATUS_OK;
}
