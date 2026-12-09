#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "garnet_vt_images.h"
#include "garnet_vt_session.h"

#define GARNET_VT_INFLIGHT_SLOTS       3u
#define GARNET_VT_DEFAULT_TIMEOUT_NS   2000000000ull
#define GARNET_VT_DEFAULT_FRAME_DUR_NS 16666667ull

/* Cross-platform numeric values matching VideoToolbox VTErrors.h. */
enum garnet_vt_status_code {
    GARNET_VT_STATUS_OK              = 0,
    GARNET_VT_STATUS_PARAMETER       = -12902,
    GARNET_VT_STATUS_ALLOC_FAILED    = -12904,
    GARNET_VT_STATUS_BAD_DATA        = -12909,
    GARNET_VT_STATUS_MALFUNCTION     = -12911,
    GARNET_VT_STATUS_ENC_MALFUNCTION = -12912,
};

enum garnet_vt_slot_state {
    GARNET_VT_SLOT_FREE      = 0,
    GARNET_VT_SLOT_RECORDING = 1,
    GARNET_VT_SLOT_SUBMITTED = 2,
    GARNET_VT_SLOT_WEDGED    = 3,
};

struct garnet_vt_telemetry {
    uint64_t frameBudgetNs;
    uint64_t totalFrames;
    uint64_t slowFrames;
    uint64_t totalDecodeNs;
    uint64_t maxDecodeNs;
    uint64_t lastDecodeNs;
};

struct garnet_vt_ring_slot {
    enum garnet_vt_slot_state state;
    uint32_t index;
    VkCommandPool videoPool;
    VkCommandPool transferPool;
    VkCommandBuffer videoCmd;
    VkCommandBuffer transferCmd;
    VkSemaphore timeline;
    uint64_t nextSignal;
    struct garnet_vt_bitstream bitstream;
    struct garnet_vt_optimal_image optimal;
    struct garnet_vt_surface_image picture;
    VkQueryPool feedback;
    VkImage downloadImage;
    uint64_t vcnSignalValue;
    uint64_t signalValue;
    uint64_t fenceId;
    uint64_t submitNs;
    uint64_t frameBudgetNs;
    int32_t targetDpbSlot;
    uint16_t targetDpbMask;
    bool hasVideo;
    bool hasTransfer;
    bool transferPending;
    bool usedStaging;
    void *userData;
};

typedef void (*garnet_vt_ring_complete_fn)(void *ctx, struct garnet_vt_ring_slot *slot,
                                           VkResult retireResult);

struct garnet_vt_ring {
    struct garnet_video_device device;
    struct garnet_vt_ring_slot slots[GARNET_VT_INFLIGHT_SLOTS];
    uint64_t nextFence;
    uint32_t head;
    uint32_t tail;
    uint32_t inFlight;
    bool poisoned;
    bool encode;
    struct garnet_vt_telemetry telemetry;
};

typedef bool (*garnet_vt_retire_poll_fn)(void *session);
typedef void (*garnet_vt_retire_destroy_fn)(void *session);

struct garnet_vt_retire_entry {
    void *session;
    garnet_vt_retire_poll_fn poll;
    garnet_vt_retire_destroy_fn destroy;
    struct garnet_vt_retire_entry *next;
};

struct garnet_vt_retire_queue {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t thread;
    bool initialized;
    bool threadStarted;
    bool stopping;
    uint32_t pollIntervalUs;
    struct garnet_vt_retire_entry *head;
    struct garnet_vt_retire_entry *tail;
    size_t pendingCount;
    uint64_t retiredCount;
};

int32_t garnet_vt_decode_error_status(VkResult decodeResult, VkResult retireResult,
                                      bool submitted, bool poisoned);

uint64_t garnet_vt_monotonic_ns(void);
uint64_t garnet_vt_frame_budget_ns(int64_t durationValue, int32_t timescale);
uint64_t garnet_vt_frame_budget_from_fps_ns(uint32_t fpsNum, uint32_t fpsDen);
void garnet_vt_telemetry_init(struct garnet_vt_telemetry *telemetry, uint64_t frameBudgetNs);
void garnet_vt_telemetry_update_budget(struct garnet_vt_telemetry *telemetry, uint64_t frameBudgetNs);
bool garnet_vt_telemetry_record(struct garnet_vt_telemetry *telemetry, uint64_t elapsedNs);

VkResult garnet_vt_ring_init(const struct garnet_video_device *device, bool encode,
                             const VkVideoProfileInfoKHR *encodeProfile,
                             struct garnet_vt_ring *ring);
void garnet_vt_ring_destroy(const struct garnet_video_device *device, struct garnet_vt_ring *ring);
VkResult garnet_vt_ring_ensure_bitstream(const struct garnet_video_device *device,
                                         const struct garnet_vt_session *session,
                                         const VkVideoProfileInfoKHR *profile,
                                         struct garnet_vt_ring_slot *slot,
                                         size_t bytes, size_t maxBytes);
VkResult garnet_vt_ring_ensure_optimal(const struct garnet_video_device *device,
                                       const VkVideoProfileInfoKHR *profile,
                                       VkExtent2D codedExtent, VkFormat format, bool toSurface,
                                       struct garnet_vt_ring_slot *slot);
VkResult garnet_vt_ring_prepare_surface(const struct garnet_video_device *device,
                                        struct garnet_vt_import_device *imports,
                                        struct garnet_vt_ring_slot *slot,
                                        const struct garnet_vt_surface *surface,
                                        VkExtent2D codedExtent, const VkVideoProfileInfoKHR *profile,
                                        bool toSurface);
VkResult garnet_vt_ring_poll_completed(struct garnet_vt_ring *ring,
                                       struct garnet_vt_import_device *imports,
                                       garnet_vt_ring_complete_fn completeFn, void *ctx);
VkResult garnet_vt_ring_acquire_slot(const struct garnet_video_device *device,
                                     struct garnet_vt_ring *ring,
                                     struct garnet_vt_import_device *imports,
                                     bool video, bool transfer, uint64_t timeoutNs,
                                     garnet_vt_ring_complete_fn completeFn, void *ctx,
                                     struct garnet_vt_ring_slot **outSlot);
/* For callers with a dedicated completion queue that already waited for a free slot. */
VkResult garnet_vt_ring_begin_free_slot(const struct garnet_video_device *device,
                                        struct garnet_vt_ring *ring, bool video, bool transfer,
                                        struct garnet_vt_ring_slot **outSlot);
void garnet_vt_ring_abort_slot(struct garnet_vt_ring *ring,
                               struct garnet_vt_import_device *imports,
                               struct garnet_vt_ring_slot *slot);
VkResult garnet_vt_ring_submit_slot(const struct garnet_video_device *device,
                                    struct garnet_vt_ring *ring,
                                    struct garnet_vt_ring_slot *slot,
                                    bool hasVideo, bool hasTransfer,
                                    uint64_t frameBudgetNs,
                                    int32_t targetDpbSlot, uint16_t targetDpbMask,
                                    void *userData);
/* Submits only the VCN decode stage immediately and defers the cross-queue transfer submit
 * until VCN completes, letting consecutive frames pipeline on VCN without blocking the submitter. */
VkResult garnet_vt_ring_submit_slot_deferred(const struct garnet_video_device *device,
                                             struct garnet_vt_ring *ring,
                                             struct garnet_vt_ring_slot *slot,
                                             bool hasVideo, bool hasTransfer,
                                             uint64_t frameBudgetNs,
                                             int32_t targetDpbSlot, uint16_t targetDpbMask,
                                             void *userData);
void garnet_vt_ring_commit_deferred_transfer(struct garnet_vt_ring *ring,
                                             struct garnet_vt_ring_slot *slot,
                                             VkResult submitResult);
void garnet_vt_ring_cancel_deferred_transfer(struct garnet_vt_ring_slot *slot);
VkResult garnet_vt_ring_retire_oldest(struct garnet_vt_ring *ring,
                                      struct garnet_vt_import_device *imports,
                                      uint64_t timeoutNs,
                                      garnet_vt_ring_complete_fn completeFn, void *ctx);
VkResult garnet_vt_ring_drain(struct garnet_vt_ring *ring,
                              struct garnet_vt_import_device *imports,
                              uint64_t timeoutNs,
                              garnet_vt_ring_complete_fn completeFn, void *ctx);
bool garnet_vt_ring_try_retire_all(struct garnet_vt_ring *ring,
                                   struct garnet_vt_import_device *imports,
                                   garnet_vt_ring_complete_fn completeFn, void *ctx);
VkResult garnet_vt_ring_flush_video_step(const struct garnet_video_device *device,
                                         struct garnet_vt_import_device *imports,
                                         struct garnet_vt_ring *ring,
                                         struct garnet_vt_ring_slot *slot,
                                         struct garnet_vt_surface_image *pendingStep,
                                         uint64_t timeoutNs);
bool garnet_vt_ring_has_inflight_staging(const struct garnet_vt_ring *ring);
bool garnet_vt_ring_has_inflight_image(const struct garnet_vt_ring *ring, VkImage image);
bool garnet_vt_ring_has_write_conflict(const struct garnet_vt_ring *ring,
                                       bool forceDrain,
                                       uint32_t writtenMask,
                                       const struct garnet_vt_optimal_image *images,
                                       uint32_t imageCount);

bool garnet_vt_retire_queue_init(struct garnet_vt_retire_queue *q, uint32_t pollIntervalUs);
bool garnet_vt_retire_queue_enqueue(struct garnet_vt_retire_queue *q, void *session,
                                    garnet_vt_retire_poll_fn pollFn,
                                    garnet_vt_retire_destroy_fn destroyFn);
size_t garnet_vt_retire_queue_pending(struct garnet_vt_retire_queue *q);
uint64_t garnet_vt_retire_queue_retired(struct garnet_vt_retire_queue *q);
void garnet_vt_retire_queue_shutdown(struct garnet_vt_retire_queue *q, bool destroyRemaining);
struct garnet_vt_retire_queue *garnet_vt_global_retire_queue(void);
