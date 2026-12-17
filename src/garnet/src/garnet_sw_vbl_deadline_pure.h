// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_sw_vbl_deadline_pure.h: Drift-free absolute Mach-deadline stepping
// for periodic software VBL timer fallback with catch-up clamp.
#pragma once

#include <stdint.h>

namespace rdna4swvbl {

struct DeadlineState {
    uint64_t nextDeadlineAbs { 0ull };
    uint64_t lastStepAbs     { 0ull };
};

inline void reset(DeadlineState &s) {
    s.nextDeadlineAbs = 0ull;
    s.lastStepAbs     = 0ull;
}

// Advance the absolute software VBL deadline by one period (stepAbs ticks):
// - Uninitialized state (initial arm, explicit reset, or HW VBL arrival),
//   a changed refresh period, or a backward clock step > 1 period re-anchors
//   cleanly at nowAbs + stepAbs.
// - Normal periodic ticks advance from the prior deadline so callback jitter
//   does not accumulate into refresh-rate drift.
// - If the next candidate deadline is already at or before nowAbs (missed >= 1
//   period), clamp back to nowAbs + stepAbs so overdue timers never storm.
inline uint64_t advance(DeadlineState &s, uint64_t nowAbs, uint64_t stepAbs) {
    if (stepAbs == 0ull) {
        reset(s);
        return 0ull;
    }

    uint64_t next = 0ull;
    if (s.nextDeadlineAbs == 0ull || s.lastStepAbs != stepAbs ||
        (s.nextDeadlineAbs > nowAbs && (s.nextDeadlineAbs - nowAbs) > stepAbs)) {
        next = (nowAbs > UINT64_MAX - stepAbs) ? UINT64_MAX : (nowAbs + stepAbs);
    } else {
        const uint64_t candidate =
            (s.nextDeadlineAbs > UINT64_MAX - stepAbs) ? UINT64_MAX : (s.nextDeadlineAbs + stepAbs);
        if (candidate <= nowAbs) {
            next = (nowAbs > UINT64_MAX - stepAbs) ? UINT64_MAX : (nowAbs + stepAbs);
        } else {
            next = candidate;
        }
    }

    s.nextDeadlineAbs = next;
    s.lastStepAbs     = stepAbs;
    return next;
}

} // namespace rdna4swvbl
