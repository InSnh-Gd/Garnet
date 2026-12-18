/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_sync.cpp - Pure-native 64-bit timeline synchronization with
 * lock-free monotonic satisfied-value caching and macOS ac_darwin backend.
 */
#include "gm_native_sync.h"

#if __has_include("garnet_mesa_abi_flags.h")
#include "garnet_mesa_abi_flags.h"
#endif

#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
#include "amd/common/darwin/ac_darwin_kext.h"
#endif

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace gm::native {

#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
namespace {

int darwin_tl_create(void *ctx, uint64_t initial_value, uint32_t flags, uint32_t *out_handle) {
    return acd_kext_timeline_create(static_cast<struct acd_kext *>(ctx), initial_value, flags, out_handle);
}

int darwin_tl_destroy(void *ctx, uint32_t handle) {
    return acd_kext_timeline_destroy(static_cast<struct acd_kext *>(ctx), handle);
}

int darwin_tl_query(void *ctx, uint32_t handle, uint64_t *out_value, uint64_t *out_flags) {
    return acd_kext_timeline_query(static_cast<struct acd_kext *>(ctx), handle, out_value, out_flags);
}

int darwin_tl_signal(void *ctx, uint32_t handle, uint64_t value, uint64_t *out_new_value) {
    return acd_kext_timeline_signal(static_cast<struct acd_kext *>(ctx), handle, value, out_new_value);
}

int darwin_tl_wait(void *ctx,
                   uint32_t handle,
                   uint64_t target_value,
                   uint64_t rel_timeout_ns,
                   bool *out_satisfied,
                   uint64_t *out_current_value) {
    return acd_kext_timeline_wait(static_cast<struct acd_kext *>(ctx),
                                  handle, target_value, rel_timeout_ns,
                                  out_satisfied, out_current_value);
}

int darwin_tl_export(void *ctx, uint32_t handle, uint64_t *out_token) {
    if (!ctx || !out_token || handle == 0u)
        return -EINVAL;
    uint64_t sin[1] = {static_cast<uint64_t>(handle)};
    uint64_t sout[2] = {0ull, 0ull};
    uint32_t nsout = 2u;
    int r = acd_kext_call(static_cast<struct acd_kext *>(ctx),
                          ACD_SEL_TIMELINE_EXPORT, sin, 1u, nullptr, 0u,
                          sout, &nsout, nullptr, nullptr);
    if (r == 0)
        *out_token = sout[0];
    return r;
}

int darwin_tl_import(void *ctx, uint64_t token, uint32_t *out_handle, uint64_t *out_value) {
    return acd_kext_timeline_import(static_cast<struct acd_kext *>(ctx), token, out_handle, out_value);
}

int darwin_tl_submit(void *ctx,
                     uint32_t ctx_id,
                     const NativeSubmitIb *ibs,
                     uint32_t num_ibs,
                     const NativeTimelineDep *waits,
                     uint32_t num_waits,
                     const NativeTimelineDep *signals,
                     uint32_t num_signals,
                     uint64_t timeout_ns,
                     NativeTimelineSubmitOut *out) {
    if (!ctx || !ibs || num_ibs == 0u || num_ibs > RDNA4N_MAX_IBS || !out)
        return -EINVAL;
    if (num_waits > RDNA4N_TIMELINE_MAX_DEPS || num_signals > RDNA4N_TIMELINE_MAX_DEPS)
        return -EINVAL;

    struct rdna4n_cs_ib wire_ibs[RDNA4N_MAX_IBS];
    for (uint32_t i = 0u; i < num_ibs; ++i) {
        wire_ibs[i].va_start = ibs[i].va_start;
        wire_ibs[i].ib_bytes = ibs[i].ib_bytes;
        wire_ibs[i].ip_type = ibs[i].ip_type;
        wire_ibs[i].flags = ibs[i].flags;
    }

    struct rdna4n_timeline_dep wire_waits[RDNA4N_TIMELINE_MAX_DEPS];
    for (uint32_t i = 0u; i < num_waits; ++i) {
        wire_waits[i].handle = waits[i].handle;
        wire_waits[i].flags = waits[i].flags;
        wire_waits[i].value = waits[i].value;
    }

    struct rdna4n_timeline_dep wire_signals[RDNA4N_TIMELINE_MAX_DEPS];
    for (uint32_t i = 0u; i < num_signals; ++i) {
        wire_signals[i].handle = signals[i].handle;
        wire_signals[i].flags = signals[i].flags;
        wire_signals[i].value = signals[i].value;
    }

    struct rdna4n_cs_timeline_out wire_out = {};
    int r = acd_kext_submit_timeline(static_cast<struct acd_kext *>(ctx),
                                     ctx_id, wire_ibs, num_ibs,
                                     false, 0u, 0u,
                                     num_waits ? wire_waits : nullptr, num_waits,
                                     num_signals ? wire_signals : nullptr, num_signals,
                                     timeout_ns, &wire_out);
    if (r == 0) {
        out->seqno = wire_out.seqno;
        out->flags = wire_out.flags;
        out->deferred_id = wire_out.deferred_id;
    }
    return r;
}

} // namespace

NativeTimelineBackendOps make_darwin_timeline_backend(void *acd_kext_ptr) {
    NativeTimelineBackendOps ops;
    ops.create = darwin_tl_create;
    ops.destroy = darwin_tl_destroy;
    ops.query = darwin_tl_query;
    ops.signal = darwin_tl_signal;
    ops.wait = darwin_tl_wait;
    ops.export_token = darwin_tl_export;
    ops.import_token = darwin_tl_import;
    ops.submit_timeline = darwin_tl_submit;
    ops.ctx = acd_kext_ptr;
    return ops;
}
#endif /* __APPLE__ && HAVE_AMDGPU_DARWIN */

/* ---- NativeTimelineEvent ---- */

NativeTimelineEvent::~NativeTimelineEvent() {
    destroy();
}

void NativeTimelineEvent::note_observed(uint64_t observed_value) {
    uint64_t cur = cached_observed_.load(std::memory_order_acquire);
    while (observed_value > cur) {
        if (cached_observed_.compare_exchange_weak(
                cur, observed_value, std::memory_order_acq_rel, std::memory_order_acquire)) {
            break;
        }
    }
}

bool NativeTimelineEvent::create(NativeTimelineBackendOps ops,
                                 uint64_t initial_value,
                                 bool shared,
                                 std::string &out_error) {
    destroy();
    if (!ops.create || !ops.destroy || !ops.query || !ops.signal || !ops.wait) {
        out_error = "incomplete NativeTimelineBackendOps";
        return false;
    }
    uint32_t h = 0u;
    const uint32_t flags = shared ? kTimelineCreateSharedFlag : 0u;
    const int r = ops.create(ops.ctx, initial_value, flags, &h);
    if (r != 0 || h == 0u) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "timeline create failed: %d", r);
        out_error = msg;
        return false;
    }

    ops_ = ops;
    handle_ = h;
    shared_ = shared;
    valid_ = true;
    poisoned_.store(false, std::memory_order_release);
    cached_observed_.store(initial_value, std::memory_order_release);
    query_traps_.store(0u, std::memory_order_relaxed);
    wait_traps_.store(0u, std::memory_order_relaxed);
    signal_traps_.store(0u, std::memory_order_relaxed);
    fast_path_hits_.store(0u, std::memory_order_relaxed);
    return true;
}

bool NativeTimelineEvent::import_shared(NativeTimelineBackendOps ops,
                                        uint64_t export_token,
                                        std::string &out_error) {
    destroy();
    if (!ops.import_token || !ops.destroy || !ops.query || !ops.signal || !ops.wait ||
        export_token == 0ull) {
        out_error = "invalid import_shared arguments or backend ops";
        return false;
    }
    uint32_t h = 0u;
    uint64_t cur_val = 0ull;
    const int r = ops.import_token(ops.ctx, export_token, &h, &cur_val);
    if (r != 0 || h == 0u) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "timeline import failed: %d", r);
        out_error = msg;
        return false;
    }

    ops_ = ops;
    handle_ = h;
    shared_ = true;
    valid_ = true;
    poisoned_.store(false, std::memory_order_release);
    cached_observed_.store(cur_val, std::memory_order_release);
    query_traps_.store(0u, std::memory_order_relaxed);
    wait_traps_.store(0u, std::memory_order_relaxed);
    signal_traps_.store(0u, std::memory_order_relaxed);
    fast_path_hits_.store(0u, std::memory_order_relaxed);
    return true;
}

void NativeTimelineEvent::destroy() {
    if (valid_ && handle_ != 0u && ops_.destroy) {
        ops_.destroy(ops_.ctx, handle_);
    }
    valid_ = false;
    shared_ = false;
    handle_ = 0u;
    poisoned_.store(false, std::memory_order_release);
    cached_observed_.store(0ull, std::memory_order_release);
}

bool NativeTimelineEvent::is_satisfied(uint64_t target_value) {
    if (!valid_)
        return false;
    if (cached_observed_.load(std::memory_order_acquire) >= target_value) {
        fast_path_hits_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }
    uint64_t live = 0ull;
    uint64_t flags = 0ull;
    if (!query_live(live, &flags))
        return false;
    return live >= target_value;
}

bool NativeTimelineEvent::query_live(uint64_t &out_value, uint64_t *out_flags) {
    out_value = 0ull;
    if (out_flags)
        *out_flags = 0ull;
    if (!valid_ || !ops_.query)
        return false;

    query_traps_.fetch_add(1u, std::memory_order_relaxed);
    uint64_t v = 0ull;
    uint64_t flags = 0ull;
    const int r = ops_.query(ops_.ctx, handle_, &v, &flags);
    if (r != 0) {
        if (r == -ECANCELED || r == -EIO)
            poisoned_.store(true, std::memory_order_release);
        return false;
    }
    if (flags & kTimelineStatePoisoned)
        poisoned_.store(true, std::memory_order_release);
    note_observed(v);
    out_value = cached_observed_.load(std::memory_order_acquire);
    if (out_flags)
        *out_flags = flags;
    return true;
}

bool NativeTimelineEvent::signal_cpu(uint64_t value, std::string &out_error) {
    if (!valid_ || !ops_.signal) {
        out_error = "timeline event is not initialized";
        return false;
    }
    if (poisoned_.load(std::memory_order_acquire)) {
        out_error = "timeline event is poisoned";
        return false;
    }
    const uint64_t cur = cached_observed_.load(std::memory_order_acquire);
    if (value < cur) {
        out_error = "timeline signal value must be monotonic (>= observed value)";
        return false;
    }
    signal_traps_.fetch_add(1u, std::memory_order_relaxed);
    uint64_t new_val = value;
    const int r = ops_.signal(ops_.ctx, handle_, value, &new_val);
    if (r != 0) {
        if (r == -ECANCELED || r == -EIO)
            poisoned_.store(true, std::memory_order_release);
        char msg[128];
        std::snprintf(msg, sizeof(msg), "timeline signal failed: %d", r);
        out_error = msg;
        return false;
    }
    note_observed(new_val >= value ? new_val : value);
    return true;
}

TimelineWaitStatus NativeTimelineEvent::wait(uint64_t target_value,
                                             uint64_t timeout_ns,
                                             uint64_t *out_observed) {
    if (!valid_ || !ops_.wait) {
        if (out_observed)
            *out_observed = 0ull;
        return TimelineWaitStatus::Invalid;
    }

    const uint64_t cached = cached_observed_.load(std::memory_order_acquire);
    if (cached >= target_value) {
        fast_path_hits_.fetch_add(1u, std::memory_order_relaxed);
        if (out_observed)
            *out_observed = cached;
        return TimelineWaitStatus::Satisfied;
    }

    if (poisoned_.load(std::memory_order_acquire)) {
        if (out_observed)
            *out_observed = cached;
        return TimelineWaitStatus::DeviceLost;
    }

    wait_traps_.fetch_add(1u, std::memory_order_relaxed);
    bool satisfied = false;
    uint64_t cur_val = cached;
    const int r = ops_.wait(ops_.ctx, handle_, target_value, timeout_ns, &satisfied, &cur_val);
    note_observed(cur_val);
    const uint64_t latest = cached_observed_.load(std::memory_order_acquire);
    if (out_observed)
        *out_observed = latest;

    if (r == 0) {
        if (satisfied || latest >= target_value) {
            note_observed(target_value);
            if (out_observed)
                *out_observed = cached_observed_.load(std::memory_order_acquire);
            return TimelineWaitStatus::Satisfied;
        }
        return TimelineWaitStatus::Timeout;
    }
    if (r == -ETIMEDOUT || r == -EAGAIN)
        return TimelineWaitStatus::Timeout;
    if (r == -ECANCELED || r == -ETIME || r == -EIO) {
        poisoned_.store(true, std::memory_order_release);
        return TimelineWaitStatus::DeviceLost;
    }
    return TimelineWaitStatus::Error;
}

bool NativeTimelineEvent::export_shared_token(uint64_t &out_token, std::string &out_error) {
    out_token = 0ull;
    if (!valid_ || !shared_) {
        out_error = "only valid shared timeline events can be exported";
        return false;
    }
    if (!ops_.export_token) {
        out_error = "backend does not support timeline export";
        return false;
    }
    uint64_t tok = 0ull;
    const int r = ops_.export_token(ops_.ctx, handle_, &tok);
    if (r != 0 || tok == 0ull) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "timeline export failed: %d", r);
        out_error = msg;
        return false;
    }
    out_token = tok;
    return true;
}

NativeTimelineDep NativeTimelineEvent::make_dep(uint64_t value, uint32_t flags) const {
    return NativeTimelineDep{handle_, flags, value};
}

NativeTimelineStats NativeTimelineEvent::stats() const {
    NativeTimelineStats s;
    s.query_traps = query_traps_.load(std::memory_order_relaxed);
    s.wait_traps = wait_traps_.load(std::memory_order_relaxed);
    s.signal_traps = signal_traps_.load(std::memory_order_relaxed);
    s.fast_path_hits = fast_path_hits_.load(std::memory_order_relaxed);
    return s;
}

/* ---- Timeline Submission Helper ---- */

bool submit_with_timelines(const NativeTimelineBackendOps &ops,
                           uint32_t ctx_id,
                           const NativeSubmitIb *ibs,
                           uint32_t num_ibs,
                           const std::vector<NativeTimelineSubmitWait> &waits,
                           const std::vector<NativeTimelineSubmitSignal> &signals,
                           uint64_t timeout_ns,
                           NativeTimelineSubmitOut &out,
                           uint32_t *out_elided_waits,
                           std::string &out_error) {
    out = {};
    if (out_elided_waits)
        *out_elided_waits = 0u;
    if (!ops.submit_timeline || !ibs || num_ibs == 0u) {
        out_error = "invalid submit_with_timelines arguments";
        return false;
    }
    if (signals.size() > kTimelineMaxDeps) {
        out_error = "timeline signal dependency count exceeds kTimelineMaxDeps";
        return false;
    }

    std::vector<NativeTimelineDep> wire_waits;
    wire_waits.reserve(waits.size());
    uint32_t elided = 0u;
    for (const auto &w : waits) {
        if (!w.event || !w.event->is_valid()) {
            out_error = "submit wait references invalid timeline event";
            return false;
        }
        if (w.event->is_poisoned()) {
            out_error = "submit wait references poisoned timeline event";
            return false;
        }
        /* Monotonic fast-path: skip kernel wait dep when target is already satisfied. */
        if (w.event->cached_value() >= w.value) {
            ++elided;
            continue;
        }
        wire_waits.push_back(w.event->make_dep(w.value, w.flags));
    }
    if (wire_waits.size() > kTimelineMaxDeps) {
        out_error = "unsatisfied timeline wait dependency count exceeds kTimelineMaxDeps";
        return false;
    }

    std::vector<NativeTimelineDep> wire_signals;
    wire_signals.reserve(signals.size());
    for (const auto &s : signals) {
        if (!s.event || !s.event->is_valid()) {
            out_error = "submit signal references invalid timeline event";
            return false;
        }
        if (s.event->is_poisoned()) {
            out_error = "submit signal references poisoned timeline event";
            return false;
        }
        wire_signals.push_back(s.event->make_dep(s.value, s.flags));
    }

    const int r = ops.submit_timeline(ops.ctx, ctx_id, ibs, num_ibs,
                                      wire_waits.empty() ? nullptr : wire_waits.data(),
                                      static_cast<uint32_t>(wire_waits.size()),
                                      wire_signals.empty() ? nullptr : wire_signals.data(),
                                      static_cast<uint32_t>(wire_signals.size()),
                                      timeout_ns, &out);
    if (r != 0) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "submit_timeline failed: %d", r);
        out_error = msg;
        return false;
    }

    if (out_elided_waits)
        *out_elided_waits = elided;
    return true;
}

} // namespace gm::native
