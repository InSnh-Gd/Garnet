// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for GarnetMetalOps ABI contract, kill-switch/VCN
// control action identifiers, and route-level Metal/native access separation.

#include <cstdint>
#include <cstdio>

#include "GarnetMetalOps.h"
#include "GarnetNativeABI.h"
#include "amd/native_metal_pure.h"
#include "amd/native_open_policy_pure.h"

static_assert(GARNET_METAL_ABI >= 6u, "GarnetMetalOps ABI must be >= 6");
static_assert((garnetmetal::kOpsCaps & GARNET_CAP_NATIVE_OPEN) != 0u, "native open cap required");
static_assert((garnetmetal::kOpsCaps & GARNET_CAP_TELEMETRY_V2) != 0u, "telemetry v2 cap required");

namespace {

using namespace rdna4native::policy;

struct Suite {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const char *label) {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    }
};

void test_g6_abi_and_route_boundaries(Suite &s) {
    s.check(kActKillSwitch == 115u && killswitch_is_action(kActKillSwitch) &&
            !killswitch_is_action(111u) && !killswitch_is_action(0u),
            "killswitch action id is 115 (does not collide with 111)");
    s.check(killswitch_arg_ok(kKillSwitchOff) && killswitch_arg_ok(kKillSwitchOn) &&
            killswitch_arg_ok(kKillSwitchQuery) && !killswitch_arg_ok(3ull),
            "killswitch arg bounds (0..2)");
    s.check(vcn_control_is_action(kActVcnControl) && !vcn_control_is_action(kActKillSwitch), "vcn control action id");

    // Verify route validity and distinct bringup vs accelerator selector spaces
    s.check(route_valid(kRouteBringup) && route_valid(kRouteAccelerator) && !route_valid(2u), "route enum bounds");
    s.check(selector_permitted(kRouteBringup, true, false, RDNA4N_SEL_READREGS, false),
            "admin bringup route allows ReadRegs");
    s.check(!selector_permitted(kRouteAccelerator, true, false, RDNA4N_SEL_READREGS, false),
            "even admin on accelerator route cannot bypass app selector set");
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_BOCREATE_APP, false),
            "accelerator route permits APP BO create alias");
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_BO_IMPORT_HOST_APP, false),
            "accelerator route permits APP host-import alias");

    // Verify Metal bridge link invariants
    s.check(garnetmetal::native_open_verdict(true, true, true, true) == garnetmetal::kOk, "bridge ready admits open");
    s.check(garnetmetal::native_open_verdict(true, true, true, false) == garnetmetal::kNotReady, "unlinked bridge fails closed");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_g6_abi_and_route_boundaries(s);
    std::printf("native_g6_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
