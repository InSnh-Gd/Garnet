#pragma once

#include <IOSurface/IOSurface.h>
#include "garnet_vt_import.h"

bool garnet_vt_describe_iosurface(IOSurfaceRef surface, struct garnet_vt_surface *out);
void garnet_vt_retain_iosurface(const void *surface);
void garnet_vt_release_iosurface(const void *surface);
void *garnet_vt_lock_iosurface(const void *surface, bool readOnly);
void garnet_vt_unlock_iosurface(const void *surface, bool readOnly);
