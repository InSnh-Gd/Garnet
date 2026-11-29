#ifndef GARNET_FX_PACING_H
#define GARNET_FX_PACING_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint64_t interpolated;
    uint64_t real;
} garnet_fx_presents;

static inline bool garnet_fx_schedule(uint64_t previous, uint64_t ready, uint64_t period,
                                      bool has_interpolation, garnet_fx_presents *out) {
    if (!ready || !period) return false;
    if (!previous) {
        *out = (garnet_fx_presents){0, ready};
        return true;
    }
    if (period > (UINT64_MAX - previous) / 2) return false;
    const uint64_t midpoint = previous + period;
    uint64_t real = midpoint + period;
    if (ready > real) {
        const uint64_t delay = ready - real;
        const uint64_t missed = (delay - 1) / period + 1;
        if (missed > (UINT64_MAX - real) / period) return false;
        real += missed * period;
    }
    *out = (garnet_fx_presents){has_interpolation && ready <= midpoint ? midpoint : 0, real};
    return true;
}

#endif
