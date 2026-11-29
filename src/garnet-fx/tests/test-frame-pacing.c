#include "../garnet_fx_pacing.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    for (uint64_t refresh = 60; refresh <= 144; refresh += 84) {
        const uint64_t period = UINT64_C(1000000000) / refresh;
        const uint64_t start = 4 * period;
        garnet_fx_presents present;
        assert(garnet_fx_schedule(start, start + period, period, true, &present));
        assert(present.interpolated == start + period);
        assert(present.real == start + 2 * period);
        assert(garnet_fx_schedule(start, start + period + 1, period, true, &present));
        assert(!present.interpolated && present.real == start + 2 * period);
        assert(garnet_fx_schedule(start, start + 6 * period + 1, period, true, &present));
        assert(!present.interpolated && present.real == start + 7 * period);
        assert(garnet_fx_schedule(present.real, start + 8 * period, period, false, &present));
        assert(!present.interpolated && present.real == start + 9 * period);
        assert(garnet_fx_schedule(0, start, period, true, &present));
        assert(!present.interpolated && present.real == start);
        assert(!garnet_fx_schedule(UINT64_MAX - period, UINT64_MAX, period, true, &present));
    }
    puts("MetalFX pacing passed at 60 and 144 Hz with late frames and reset");
    return 0;
}
