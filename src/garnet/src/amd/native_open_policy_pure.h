// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_open_policy_pure.h: Pure user-client open admission, route/role
// selector policy, canonical APP selector aliasing, and VideoToolbox helper
// identification.

#pragma once

#include <stdint.h>

#include "../GarnetNativeABI.h"
#include "garnet_latch_pure.h"

namespace rdna4native { namespace policy {

using rdna4latch::kLatchUnset;
using rdna4latch::kLatchOff;
using rdna4latch::kLatchOn;

constexpr uint32_t kWindowServerUid = 88u;
constexpr uint32_t kAppMinUid       = 501u;

constexpr uint32_t latch_value(bool present, uint32_t val) {
    return (!present || val != 0u) ? kLatchOn : kLatchOff;
}

constexpr bool latch_is_on(uint32_t latch) {
    return latch == kLatchOn;
}

enum OpenReason : uint32_t {
    kReasonAdmin         = 0u,
    kReasonWindowServer  = 1u,
    kReasonWsArgOff      = 2u,
    kReasonWsAlreadyOpen = 3u,
    kReasonNotPrivileged = 4u,
    kReasonApp           = 5u,
    kReasonAppNotAllowed = 6u,
    kReasonCount         = 7u,
};

struct OpenDecision {
    bool       admit;
    OpenReason reason;
};

constexpr const char *open_reason_text(OpenReason r) {
    switch (r) {
    case kReasonAdmin:         return "root (euid == 0)";
    case kReasonWindowServer:  return "WindowServer (uid 88)";
    case kReasonWsArgOff:      return "uid 88 refused (garnet-metal-ws=0)";
    case kReasonWsAlreadyOpen: return "uid 88 refused (session already open)";
    case kReasonNotPrivileged: return "not root (euid != 0)";
    case kReasonApp:           return "application (uid >= 501)";
    case kReasonAppNotAllowed: return "application refused (policy)";
    default:                   return "?";
    }
}

constexpr OpenDecision open_decision(bool admin, uint32_t uid, bool wsArg, bool alreadyOpen) {
    if (admin) return OpenDecision{ true, kReasonAdmin };
    if (uid == kWindowServerUid) {
        if (!wsArg)      return OpenDecision{ false, kReasonWsArgOff };
        if (alreadyOpen) return OpenDecision{ false, kReasonWsAlreadyOpen };
        return OpenDecision{ true, kReasonWindowServer };
    }
    return OpenDecision{ false, kReasonNotPrivileged };
}

constexpr OpenDecision app_refine(OpenDecision base, uint32_t uid, bool appsOn, bool onAllow) {
    if (!appsOn || base.admit || base.reason != kReasonNotPrivileged || uid < kAppMinUid) {
        return base;
    }
    return onAllow ? OpenDecision{ true, kReasonApp } : OpenDecision{ false, kReasonAppNotAllowed };
}

enum Route : uint32_t {
    kRouteBringup     = 0u,
    kRouteAccelerator = 1u,
};

constexpr bool route_valid(uint32_t r) {
    return r == kRouteBringup || r == kRouteAccelerator;
}

constexpr bool start_provider_ok(Route route, bool isOwner, bool isAccel) {
    if (route == kRouteBringup)     return isOwner;
    if (route == kRouteAccelerator) return isAccel;
    return false;
}

constexpr bool selector_allowed_for_windowserver(uint32_t sel) {
    return sel <= 14u || (sel >= 21u && sel <= 32u) || sel == 39u ||
           (sel >= RDNA4N_SEL_SDMA_RING_ALLOC && sel <= RDNA4N_SEL_SUBMIT_TIMELINE) ||
           sel == RDNA4N_SEL_IOACCEL_RES_IMPORT || sel == RDNA4N_SEL_IOACCEL_RES_SYNC_STATE;
}

constexpr bool selector_allowed(bool admin, uint32_t sel) {
    return admin || selector_allowed_for_windowserver(sel);
}

constexpr bool selector_allowed_for_app(uint32_t sel, bool videoHelper = false) {
    const bool common = (sel == 0u) || (sel == 1u) || (sel >= 3u && sel <= 8u) ||
                        (sel == 21u) || (sel >= 29u && sel <= 32u) ||
                        (sel >= RDNA4N_SEL_SDMA_RING_ALLOC && sel <= RDNA4N_SEL_SUBMIT_TIMELINE) ||
                        sel == RDNA4N_SEL_IOACCEL_RES_IMPORT ||
                        sel == RDNA4N_SEL_IOACCEL_RES_SYNC_STATE;
    if (videoHelper) return common;
    return common || sel == 27u || sel == 28u || sel == 39u ||
           sel == RDNA4N_SEL_UMQ_CREATE || sel == RDNA4N_SEL_UMQ_DESTROY;
}

constexpr uint32_t canonical_app_selector(uint32_t sel) {
    switch (sel) {
    case RDNA4N_SEL_BOCREATE_APP:       return RDNA4N_SEL_BOCREATE;
    case RDNA4N_SEL_BO_IMPORT_HOST_APP: return RDNA4N_SEL_BO_IMPORT_HOST;
    case RDNA4N_SEL_BUFFER_COPY_APP:    return RDNA4N_SEL_BUFFER_COPY;
    default:                            return sel;
    }
}

constexpr bool route_selector_ok(Route route, uint32_t sel, bool videoHelper = false) {
    if (route == kRouteBringup)     return true;
    if (route == kRouteAccelerator) return selector_allowed_for_app(sel, videoHelper);
    return false;
}

constexpr bool selector_permitted(Route route, bool admin, bool app, uint32_t sel, bool videoHelper = false) {
    if (!route_selector_ok(route, sel, videoHelper)) return false;
    if (route == kRouteAccelerator) return true;
    return app ? selector_allowed_for_app(sel, videoHelper) : selector_allowed(admin, sel);
}

constexpr bool str_eq(const char *a, const char *b) {
    if (a == nullptr || b == nullptr) return false;
    for (uint32_t i = 0u; ; ++i) {
        if (a[i] != b[i]) return false;
        if (b[i] == '\0') return true;
    }
}

constexpr bool video_helper_name(const char *name) {
    return str_eq(name, "VTDecoderXPCSer") ||
           str_eq(name, "VTDecoderXPCServ") ||
           str_eq(name, "VTDecoderXPCService") ||
           str_eq(name, "VTDecoderXPCServiceZonto") ||
           str_eq(name, "VTEncoderXPCSer") ||
           str_eq(name, "VTEncoderXPCServ") ||
           str_eq(name, "VTEncoderXPCService") ||
           str_eq(name, "VTEncoderXPCServiceZonto") ||
           str_eq(name, "GarnetVideoDec") ||
           str_eq(name, "GarnetVideoDecoder") ||
           str_eq(name, "replayd");
}

constexpr bool import_caller_ok(const void *curTask, const void *ownerTask) {
    return curTask != nullptr && ownerTask != nullptr && curTask == ownerTask;
}

constexpr uint32_t kActKillSwitch  = 115u;
constexpr uint64_t kKillSwitchOff  = 0ull;
constexpr uint64_t kKillSwitchOn   = 1ull;
constexpr uint64_t kKillSwitchQuery = 2ull;
constexpr uint32_t kActVcnControl  = 116u;

constexpr bool killswitch_is_action(uint32_t action) {
    return action == kActKillSwitch;
}

constexpr bool killswitch_arg_ok(uint64_t arg) {
    return arg <= kKillSwitchQuery;
}

constexpr bool vcn_control_is_action(uint32_t action) {
    return action == kActVcnControl;
}

} } // namespace rdna4native::policy
