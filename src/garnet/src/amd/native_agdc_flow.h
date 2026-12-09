// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host-testable sequencing flow for publishing GarnetAGDC.

#pragma once

#include "native_agdc_pure.h"

namespace rdna4agdc {

template <class E>
inline uint32_t native_flow(E &e, uint64_t arg) {
    if (!arg_ok(arg)) return kBadArg;
    if (arg == 0ull) return kPublished;
    if (!e.latch_on()) return kOff;
    if (e.published()) return kAlready;
    const uint64_t am = e.agdc_meta();
    if (am == 0ull) return kNoAgdc;
    const uint64_t pm = e.pipe_meta();
    if (pm == 0ull) return kNoFamily;
    if (!kptr_ok(am) || !kptr_ok(pm) || am == pm) return kSlide;
    const uint32_t cc = e.class_checks(am);
    if (cc != kPublished) return cc;
    if (!e.have_targets()) return kNoFbPci;
    if (!e.wrangler()) return kNoWrangler;
    return e.build(am);
}

} // namespace rdna4agdc
