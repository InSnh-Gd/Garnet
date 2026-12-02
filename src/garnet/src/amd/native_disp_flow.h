// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_disp_flow.h: Pure arm/disarm, WindowServer reload-window, and
// HUNG auto-disarm flow helpers driven by native_disp.cpp and host tests.

#pragma once

#include <stdint.h>

#include "native_disp_pure.h"

namespace rdna4disp {

template <class Env>
inline uint32_t reload_state_flow(Env &e, uint64_t *remNsOut) {
    ReloadWin &rw = e.rw();
    if (rw.state == 0u) {
        if (remNsOut) *remNsOut = 0ull;
        return 0u;
    }
    const uint64_t now = e.now_ns();
    if (now < rw.openedNs || (now - rw.openedNs) >= kReloadWindowNs) {
        rw.state = 0u;
        if (remNsOut) *remNsOut = 0ull;
        return 0u;
    }
    if (remNsOut) *remNsOut = kReloadWindowNs - (now - rw.openedNs);
    return rw.state;
}

template <class Env>
inline void reload_open_flow(Env &e) {
    ReloadWin &rw = e.rw();
    rw.state     = 1u;
    rw.openedNs  = e.now_ns();
    rw.tolerated = 0u;
    e.note_reload(rw.state);
}

template <class Env>
inline uint32_t arm_flow(Env &e, uint64_t arg) {
    if (!e.latch_on()) return kNotReady;
    if (arg == 0ull) {
        e.disarm();
        e.clear_autodisarm();
        return kOk;
    }
    if (arg != 1ull) return kBadArg;
    if (e.hung()) return kHung;
    if ((e.facts() & kNeedFacts) != kNeedFacts || !e.accel_layout_ok()) return kNotReady;
    const PipeProbe p = e.probe_pipe();
    if (!p.accelOk || !p.dmReadable || !p.havePipe || !p.classOurs || !p.traced ||
        !p.backAccel || !p.backDm || !p.backFb || !p.fbOurs || p.count == 0u) {
        return kNoPipe;
    }
    if (!e.arm_write(1u)) return kNotReady;
    e.clear_autodisarm();
    return kOk;
}

template <class Env>
inline bool ws_client_closed_flow(Env &e, bool closingIsWsSession) {
    if (!ws_close_disarms(e.latch_on(), closingIsWsSession)) return false;
    if (!e.armed()) return false;
    uint64_t rem = 0ull;
    const uint32_t st = reload_state_flow(e, &rem);
    if (st != 0u) {
        ReloadWin &rw = e.rw();
        rw.state = 2u;
        ++rw.tolerated;
        e.note_reload(rw.state);
        return false;
    }
    e.disarm();
    e.note_autodisarm(kAdWsClose);
    return true;
}

template <class Env>
inline bool hung_latched_flow(Env &e) {
    e.rw().state = 0u;
    if (!e.armed()) return false;
    e.disarm();
    e.note_autodisarm(kAdHung);
    return true;
}

template <class Env>
inline int init_fb_flow(Env &e, uint64_t pipeAddr, uint64_t fbAddr, uint64_t *retOut) {
    if (retOut) *retOut = 0ull;
    if (!e.latch_on() || !e.armed() || !e.known_pipe(pipeAddr)) return 0;
    uint64_t rem = 0ull;
    const bool inReload = reload_state_flow(e, &rem) != 0u;
    if (!inReload) {
        CrashGuard &g = e.guard();
        ++g.n;
        g.lastNs = e.now_ns();
    } else {
        e.rw().state = 0u;
    }
    e.note_init_fb(pipeAddr, fbAddr);
    return 1;
}

} // namespace rdna4disp
