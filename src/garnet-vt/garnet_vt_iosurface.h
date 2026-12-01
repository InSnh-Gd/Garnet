#pragma once

#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include "garnet_vt_import.h"

void garnet_vt_ensure_rgba_pixel_format_description(void);
bool garnet_vt_describe_iosurface(IOSurfaceRef surface, struct garnet_vt_surface *out);
bool garnet_vt_stage_pixel_buffer(CVPixelBufferRef source, CVPixelBufferRef *stagingSlot,
                                  uint32_t width, uint32_t height, OSType pixelFormat,
                                  struct garnet_vt_surface *out);
void garnet_vt_retain_iosurface(const void *surface);
void garnet_vt_release_iosurface(const void *surface);
void *garnet_vt_lock_iosurface(const void *surface, bool readOnly);
void garnet_vt_unlock_iosurface(const void *surface, bool readOnly);
