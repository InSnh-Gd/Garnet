/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_sync.h - Pure-native 64-bit timeline synchronization for MTLEvent
 * and MTLSharedEvent over Garnet.kext / Mesa ac_darwin_sync
 * (RDNA4N_SEL_SUBMIT_TIMELINE / TIMELINE_QUERY / TIMELINE_WAIT) with a
 * lock-free monotonic cached satisfied-value fast-path.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_SYNC_H
#define GARNET_METAL_NATIVE_GM_NATIVE_SYNC_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gm::native {

inline constexpr uint32_t kTimelineMaxDeps          = 8u;
inline constexpr uint32_t kTimelineCreateSharedFlag = (1u << 0);
inline constexpr uint32_t kTimelineStatePoisoned    = (1u << 0);
inline constexpr uint32_t kTimelineStateShared      = (1u << 1);
inline constexpr uint32_t kTimelineStateGpuPending  = (1u << 2);
inline constexpr uint64_t kTimelineTimeoutInfinite  = 0xFFFFFFFFFFFFFFFFull;

/* Matches struct rdna4n_timeline_dep wire layout (16 bytes). */
struct NativeTimelineDep {
    uint32_t handle = 0;
    uint32_t flags  = 0;
    uint64_t value  = 0;
};
static_assert(sizeof(NativeTimelineDep) == 16u, "NativeTimelineDep must match rdna4n_timeline_dep");

/* Matches struct rdna4n_cs_ib wire layout for timeline submissions. */
struct NativeSubmitIb {
    uint64_t va_start = 0;
    uint32_t ib_bytes = 0;
    uint32_t ip_type  = 0;
    uint32_t flags    = 0;
};

struct NativeTimelineSubmitOut {
    uint64_t seqno       = 0;
    uint32_t flags       = 0;
    uint32_t deferred_id = 0;
};

enum class TimelineWaitStatus : uint8_t {
    Satisfied  = 0,
    Timeout    = 1,
    DeviceLost = 2,
    Invalid    = 3,
    Error      = 4,
};

struct NativeTimelineStats {
    uint64_t query_traps         = 0;
    uint64_t wait_traps          = 0;
    uint64_t signal_traps        = 0;
    uint64_t fast_path_hits      = 0;
    uint64_t elided_submit_waits = 0;
};

/*
 * Backend transport ops for 64-bit timeline syncobjs.
 * Return 0 on success or -errno on failure (-ETIMEDOUT / -ETIME / -ECANCELED / -EINVAL).
 */
struct NativeTimelineBackendOps {
    int (*create)(void *ctx, uint64_t initial_value, uint32_t flags, uint32_t *out_handle) = nullptr;
    int (*destroy)(void *ctx, uint32_t handle) = nullptr;
    int (*query)(void *ctx, uint32_t handle, uint64_t *out_value, uint64_t *out_flags) = nullptr;
    int (*signal)(void *ctx, uint32_t handle, uint64_t value, uint64_t *out_new_value) = nullptr;
    int (*wait)(void *ctx,
                uint32_t handle,
                uint64_t target_value,
                uint64_t rel_timeout_ns,
                bool *out_satisfied,
                uint64_t *out_current_value) = nullptr;
    int (*export_token)(void *ctx, uint32_t handle, uint64_t *out_token) = nullptr;
    int (*import_token)(void *ctx, uint64_t token, uint32_t *out_handle, uint64_t *out_value) = nullptr;
    int (*submit_timeline)(void *ctx,
                           uint32_t ctx_id,
                           const NativeSubmitIb *ibs,
                           uint32_t num_ibs,
                           const NativeTimelineDep *waits,
                           uint32_t num_waits,
                           const NativeTimelineDep *signals,
                           uint32_t num_signals,
                           uint64_t timeout_ns,
                           NativeTimelineSubmitOut *out) = nullptr;
    void *ctx = nullptr;
};

#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
/* Build live macOS backend over Mesa ac_darwin_kext (borrowed acd_kext*, not owned). */
NativeTimelineBackendOps make_darwin_timeline_backend(void *acd_kext_ptr);
#endif

/*
 * Pure-native 64-bit timeline event (backs both MTLEvent and MTLSharedEvent).
 * Maintains a lock-free monotonic cached_observed_ watermark so satisfied
 * queries and waits bypass TIMELINE_QUERY / TIMELINE_WAIT userclient traps.
 */
class NativeTimelineEvent {
public:
    NativeTimelineEvent() = default;
    ~NativeTimelineEvent();

    NativeTimelineEvent(const NativeTimelineEvent &) = delete;
    NativeTimelineEvent &operator=(const NativeTimelineEvent &) = delete;

    /* Create a local MTLEvent (shared=false) or cross-process MTLSharedEvent (shared=true). */
    bool create(NativeTimelineBackendOps ops,
                uint64_t initial_value,
                bool shared,
                std::string &out_error);

    /* Import an existing cross-process MTLSharedEvent from a 64-bit export token. */
    bool import_shared(NativeTimelineBackendOps ops,
                       uint64_t export_token,
                       std::string &out_error);

    void destroy();

    bool is_valid() const { return valid_; }
    bool is_shared() const { return shared_; }
    bool is_poisoned() const { return poisoned_.load(std::memory_order_acquire); }
    uint32_t kernel_handle() const { return handle_; }

    /* Zero-trap cached watermark read (may lag behind GPU progress until queried). */
    uint64_t cached_value() const { return cached_observed_.load(std::memory_order_acquire); }

    /*
     * Monotonic satisfied check:
     * - Returns true immediately with 0 userclient traps when cached_observed_ >= target.
     * - Otherwise traps once via TIMELINE_QUERY and monotonically advances cached_observed_.
     */
    bool is_satisfied(uint64_t target_value);

    /* Live query via TIMELINE_QUERY (for MTLSharedEvent.signaledValue getter). */
    bool query_live(uint64_t &out_value, uint64_t *out_flags = nullptr);

    /* Host CPU signal (MTLSharedEvent.signaledValue setter). */
    bool signal_cpu(uint64_t value, std::string &out_error);

    /*
     * Monotonic wait:
     * - Returns Satisfied immediately with 0 userclient traps when cached_observed_ >= target.
     * - Otherwise traps via TIMELINE_WAIT and monotonically advances cached_observed_.
     */
    TimelineWaitStatus wait(uint64_t target_value,
                            uint64_t timeout_ns,
                            uint64_t *out_observed = nullptr);

    /* Export a 64-bit cross-process handle token (requires shared=true). */
    bool export_shared_token(uint64_t &out_token, std::string &out_error);

    /* Record an externally observed completion value (monotonically advances cache). */
    void note_observed(uint64_t observed_value);

    /* Build wire dependency for RDNA4N_SEL_SUBMIT_TIMELINE. */
    NativeTimelineDep make_dep(uint64_t value, uint32_t flags = 0u) const;

    NativeTimelineStats stats() const;

private:
    bool valid_                       = false;
    bool shared_                      = false;
    uint32_t handle_                  = 0;
    NativeTimelineBackendOps ops_     = {};
    std::atomic<uint64_t> cached_observed_{0};
    std::atomic<bool> poisoned_{false};
    std::atomic<uint64_t> query_traps_{0};
    std::atomic<uint64_t> wait_traps_{0};
    std::atomic<uint64_t> signal_traps_{0};
    std::atomic<uint64_t> fast_path_hits_{0};
};

struct NativeTimelineSubmitWait {
    NativeTimelineEvent *event = nullptr;
    uint64_t             value = 0;
    uint32_t             flags = 0;
};

struct NativeTimelineSubmitSignal {
    NativeTimelineEvent *event = nullptr;
    uint64_t             value = 0;
    uint32_t             flags = 0;
};

/*
 * Submit PM4 IBs with timeline wait/signal dependencies via RDNA4N_SEL_SUBMIT_TIMELINE.
 * Already-satisfied waits (cached_value() >= wait.value) are elided before trapping
 * into the kernel; unsatisfied waits and all signals are validated (<= kTimelineMaxDeps)
 * and forwarded verbatim.
 */
bool submit_with_timelines(const NativeTimelineBackendOps &ops,
                           uint32_t ctx_id,
                           const NativeSubmitIb *ibs,
                           uint32_t num_ibs,
                           const std::vector<NativeTimelineSubmitWait> &waits,
                           const std::vector<NativeTimelineSubmitSignal> &signals,
                           uint64_t timeout_ns,
                           NativeTimelineSubmitOut &out,
                           uint32_t *out_elided_waits,
                           std::string &out_error);

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_SYNC_H */
