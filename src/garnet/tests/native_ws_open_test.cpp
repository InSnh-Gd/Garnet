// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for user-client open admission, route/role selector
// policy, WindowServer/app privilege separation, and video helper isolation.

#include <cstdint>
#include <cstdio>

#include "GarnetNativeABI.h"
#include "amd/garnet_submit_pure.h"
#include "amd/native_metal_pure.h"
#include "amd/native_open_policy_pure.h"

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

void test_open_and_selector_policy(Suite &s) {
    // Open admission for root, WindowServer (uid 88), and applications (uid >= 501)
    s.check(open_decision(true, 0u, false, true).admit, "root always admitted");
    s.check(open_decision(false, kWindowServerUid, true, false).reason == kReasonWindowServer,
            "WS admitted when enabled and not already open");
    s.check(!open_decision(false, kWindowServerUid, false, false).admit &&
            open_decision(false, kWindowServerUid, false, false).reason == kReasonWsArgOff,
            "WS refused when boot-arg disabled");
    s.check(!open_decision(false, kWindowServerUid, true, true).admit &&
            open_decision(false, kWindowServerUid, true, true).reason == kReasonWsAlreadyOpen,
            "duplicate WS open refused");

    const auto base_app = open_decision(false, 501u, true, false);
    s.check(!base_app.admit && base_app.reason == kReasonNotPrivileged, "unprivileged app needs refinement");
    s.check(app_refine(base_app, 501u, true, true).admit &&
            app_refine(base_app, 501u, true, true).reason == kReasonApp, "allowed uid>=501 app admitted");
    s.check(!app_refine(base_app, 501u, true, false).admit &&
            app_refine(base_app, 501u, true, false).reason == kReasonAppNotAllowed, "policy-denied app refused");
    s.check(!app_refine(base_app, 500u, true, true).admit, "system uid < 501 not promoted as app");

    // Provider route binding
    s.check(start_provider_ok(kRouteBringup, true, false) && !start_provider_ok(kRouteBringup, false, true),
            "bringup route requires GarnetDriver owner");
    s.check(start_provider_ok(kRouteAccelerator, false, true) && !start_provider_ok(kRouteAccelerator, true, false),
            "accelerator route requires GarnetAccel provider");

    // Selector isolation: apps cannot call bringup/display/reg-read selectors on accelerator route
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_QUERYINFO, false),
            "app allowed QueryInfo");
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_SUBMIT, false),
            "app allowed CS submit");
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_BUFFER_COPY_APP, false),
            "app allowed buffer copy alias");
    s.check(!selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_READREGS, false),
            "app blocked from ReadRegs");
    s.check(!selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_SCAN_QUERY, false),
            "app blocked from scanout query");

    // Video helper processes are further restricted from display-sync/buffer-copy selectors 27/28/39
    s.check(video_helper_name("VTDecoderXPCService") && video_helper_name("GarnetVideoDecoder") &&
            video_helper_name("replayd") && !video_helper_name("WindowServer"),
            "video helper process matching");
    s.check(!selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_BUFFER_COPY_APP, true),
            "video helper blocked from buffer copy");
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_BO_IMPORT_HOST_APP, true),
            "video helper allowed host import");

    // Canonical selector aliasing
    s.check(canonical_app_selector(RDNA4N_SEL_BOCREATE_APP) == RDNA4N_SEL_BOCREATE &&
            canonical_app_selector(RDNA4N_SEL_BO_IMPORT_HOST_APP) == RDNA4N_SEL_BO_IMPORT_HOST &&
            canonical_app_selector(RDNA4N_SEL_BUFFER_COPY_APP) == RDNA4N_SEL_BUFFER_COPY,
            "APP selector aliases canonicalize cleanly");

    // Host-import caller task ownership guard
    int task_a = 1, task_b = 2;
    s.check(import_caller_ok(&task_a, &task_a) && !import_caller_ok(&task_a, &task_b) &&
            !import_caller_ok(nullptr, &task_a), "import_caller_ok enforces exact task match");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_open_and_selector_policy(s);
    std::printf("native_ws_open_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
