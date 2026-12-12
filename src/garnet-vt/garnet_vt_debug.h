#pragma once

#include <stdio.h>
#include <stdlib.h>

static inline int garnet_vt_debug(void) {
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("GARNET_VT_DEBUG") != NULL;
    return enabled;
}

#define VT_LOG(...) do { if (garnet_vt_debug()) { fprintf(stderr, __VA_ARGS__); fflush(stderr); } } while (0)
