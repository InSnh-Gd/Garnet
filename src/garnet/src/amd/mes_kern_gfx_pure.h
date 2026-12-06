// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// mes_kern_gfx_pure.h: Kernel-managed per-session MES hardware graphics queue
// state machine, GFXOFF idle-unmap coordination, single-queue isolated reset
// with gParkRootPa parking, and S3/RunPM suspend/resume transitions.

#pragma once

#include <stdint.h>

namespace amdgpu::mes_kern_gfx {

constexpr uint32_t kMaxDynamicQueues = 64u;
constexpr uint32_t kWsReservedVmid   = 8u;
constexpr uint32_t kMesDynamicVmidLo = 1u;
constexpr uint32_t kMesDynamicVmidHi = 7u;
constexpr uint32_t kMesVmidMask      = 0x00FEu; // VMID 1..7

enum class QueueState : uint8_t {
    Free      = 0,
    Unmapped  = 1, // Allocated for session, lazily mapped on submit (GFXOFF/S3 friendly)
    Mapped    = 2, // Active in MES hardware scheduler (ADD_QUEUE succeeded)
    Parked    = 3, // Faulted/reset session parked on gParkRootPa (isolated from peers)
};

struct QueueSlot {
    QueueState state         { QueueState::Free };
    uint32_t   sessionId     { 0u };
    uint32_t   sessionSlot   { 0u };
    bool       isWindowServer { false };
    uint64_t   ptRootPa      { 0ull };
    uint64_t   swWptr        { 0ull };
    uint64_t   hwRptr        { 0ull };
    uint64_t   emittedSeq    { 0ull };
    uint64_t   retiredSeq    { 0ull };
    uint64_t   doorbellOffset { 0ull };
    uint32_t   resetCount    { 0u };
    bool       affectedByReset { false };

    bool has_in_flight() const {
        return (swWptr != hwRptr) || (emittedSeq > retiredSeq);
    }
};

enum class ResetDisposition : uint8_t {
    IsolatedQueueReset = 0, // Non-WS session: MESSchOp::RESET + REMOVE_QUEUE + gParkRootPa
    GlobalRecovery     = 1, // WS hung or MES RESET failed -> fall back to global GPU recovery
};

// Pure manager for kernel-managed per-session MES GFX hardware queues.
struct Manager {
    QueueSlot slots[kMaxDynamicQueues] {};
    uint64_t  parkRootPa               { 0ull };
    bool      mesEnabled               { true };
    bool      suspended                { false };

    void init(uint64_t parkPa, bool enabled = true) {
        parkRootPa = parkPa;
        mesEnabled = enabled;
        suspended  = false;
        for (uint32_t i = 0u; i < kMaxDynamicQueues; ++i) {
            slots[i] = QueueSlot {};
        }
    }

    // Allocate a kernel-managed MES GFX queue slot for a regular app session.
    // WindowServer keeps its dedicated high-priority queue and VMID 8.
    int32_t alloc_session(uint32_t sessionSlot, uint32_t sessionId,
                          uint64_t ptRootPa, bool isWs,
                          uint64_t doorbellOffset = 0ull) {
        if (!mesEnabled || sessionId == 0u || ptRootPa == 0ull) return -1;
        if (isWs) return -1; // WindowServer stays on dedicated VMID 8 high-priority path
        for (uint32_t i = 0u; i < kMaxDynamicQueues; ++i) {
            if (slots[i].state == QueueState::Free) {
                QueueSlot &q = slots[i];
                q = QueueSlot {};
                q.state          = QueueState::Unmapped; // Lazy ADD_QUEUE on first submit
                q.sessionId      = sessionId;
                q.sessionSlot    = sessionSlot;
                q.isWindowServer = false;
                q.ptRootPa       = ptRootPa;
                q.doorbellOffset = doorbellOffset;
                return static_cast<int32_t>(i);
            }
        }
        return -1;
    }

    // Refuse freeing a still-mapped slot without unmapping it from MES first.
    bool free_session(uint32_t idx) {
        if (idx >= kMaxDynamicQueues) return false;
        if (slots[idx].state == QueueState::Mapped) return false;
        slots[idx] = QueueSlot {};
        return true;
    }

    template <class RemoveQueueFn>
    bool free_session(uint32_t idx, RemoveQueueFn removeFn) {
        if (idx >= kMaxDynamicQueues) return false;
        QueueSlot &q = slots[idx];
        if (q.state == QueueState::Mapped) {
            if (!removeFn(idx, q.doorbellOffset)) return false;
        }
        q = QueueSlot {};
        return true;
    }

    // True ONLY when at least one mapped queue has actual in-flight work
    // (sw_wptr != hw_rptr or emittedSeq > retiredSeq), never blocking GFXOFF when idle.
    bool any_in_flight() const {
        for (uint32_t i = 0u; i < kMaxDynamicQueues; ++i) {
            if (slots[i].state == QueueState::Mapped && slots[i].has_in_flight()) {
                return true;
            }
        }
        return false;
    }

    uint32_t mapped_count() const {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kMaxDynamicQueues; ++i) {
            if (slots[i].state == QueueState::Mapped) ++n;
        }
        return n;
    }

    // Lazy ADD_QUEUE before submitting work under ScopedGfxOffGuard.
    template <class AddQueueFn>
    bool ensure_mapped_for_submit(uint32_t idx, AddQueueFn addFn) {
        if (suspended || idx >= kMaxDynamicQueues) return false;
        QueueSlot &q = slots[idx];
        if (q.state == QueueState::Mapped) return true;
        if (q.state != QueueState::Unmapped) return false; // Free or Parked -> refuse
        if (!addFn(idx, q.ptRootPa, q.doorbellOffset)) return false;
        q.state = QueueState::Mapped;
        return true;
    }

    // Called when GFXOFF idle hysteresis expires: REMOVE_QUEUE all idle mapped queues
    // before issuing PPSMC::AllowGfxOff. Returns false if any queue became busy.
    template <class RemoveQueueFn>
    bool unmap_idle_for_gfxoff(RemoveQueueFn removeFn) {
        if (any_in_flight()) return false;
        for (uint32_t i = 0u; i < kMaxDynamicQueues; ++i) {
            QueueSlot &q = slots[i];
            if (q.state == QueueState::Mapped) {
                if (q.has_in_flight()) return false;
                if (!removeFn(i, q.doorbellOffset)) return false;
                q.state = QueueState::Unmapped;
            }
        }
        return true;
    }

    // Single-queue timeout isolation: non-WS session gets MESSchOp::RESET + REMOVE_QUEUE
    // + gParkRootPa parking and sets affectedByReset ONLY on the offending session.
    template <class ResetQueueFn, class RemoveQueueFn>
    ResetDisposition handle_timeout(uint32_t idx, ResetQueueFn resetFn, RemoveQueueFn removeFn) {
        if (idx >= kMaxDynamicQueues) return ResetDisposition::GlobalRecovery;
        QueueSlot &q = slots[idx];
        if (q.isWindowServer || q.state != QueueState::Mapped) {
            return ResetDisposition::GlobalRecovery;
        }
        if (!resetFn(idx, q.doorbellOffset)) {
            return ResetDisposition::GlobalRecovery;
        }
        if (!removeFn(idx, q.doorbellOffset)) {
            return ResetDisposition::GlobalRecovery;
        }
        q.ptRootPa        = parkRootPa;
        q.swWptr          = q.hwRptr;
        q.retiredSeq      = q.emittedSeq;
        q.state           = QueueState::Parked;
        q.affectedByReset = true;
        q.resetCount++;
        return ResetDisposition::IsolatedQueueReset;
    }

    bool session_affected_by_reset(uint32_t sessionId) const {
        if (sessionId == 0u) return false;
        for (uint32_t i = 0u; i < kMaxDynamicQueues; ++i) {
            if (slots[i].sessionId == sessionId && slots[i].affectedByReset) {
                return true;
            }
        }
        return false;
    }

    // S3 / RunPM quiesce: unmap all mapped queues and mark suspended.
    template <class RemoveQueueFn>
    uint32_t quiesce_for_sleep(RemoveQueueFn removeFn) {
        suspended = true;
        uint32_t unmapped = 0u;
        for (uint32_t i = 0u; i < kMaxDynamicQueues; ++i) {
            QueueSlot &q = slots[i];
            if (q.state == QueueState::Mapped) {
                if (removeFn(i, q.doorbellOffset)) {
                    q.state = QueueState::Unmapped;
                    ++unmapped;
                }
            }
        }
        return unmapped;
    }

    // S3 / RunPM resume: clear suspended so active sessions lazily ADD_QUEUE on next submit.
    void resume_from_sleep() {
        suspended = false;
    }
};

} // namespace amdgpu::mes_kern_gfx
