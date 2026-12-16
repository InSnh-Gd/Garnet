#include "garnet_vt_pipeline.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DeviceProc(name) ((PFN_##name)device->getDeviceProcAddr(device->device, #name))

int32_t garnet_vt_decode_error_status(VkResult decodeResult, VkResult retireResult,
                                      bool submitted, bool poisoned) {
    if (decodeResult == VK_SUCCESS && retireResult == VK_SUCCESS && !poisoned)
        return GARNET_VT_STATUS_OK;
    if (submitted || poisoned || retireResult != VK_SUCCESS)
        return GARNET_VT_STATUS_MALFUNCTION;
    if (decodeResult == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR || decodeResult == VK_INCOMPLETE)
        return GARNET_VT_STATUS_BAD_DATA;
    if (decodeResult == VK_ERROR_OUT_OF_HOST_MEMORY)
        return GARNET_VT_STATUS_ALLOC_FAILED;
    return GARNET_VT_STATUS_MALFUNCTION;
}

uint64_t garnet_vt_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t garnet_vt_frame_budget_ns(int64_t durationValue, int32_t timescale) {
    if (durationValue <= 0 || timescale <= 0) return GARNET_VT_DEFAULT_FRAME_DUR_NS;
    const double ns = ((double)durationValue * 1e9) / (double)timescale;
    if (!(ns >= 100000.0 && ns <= 10000000000.0)) return GARNET_VT_DEFAULT_FRAME_DUR_NS;
    return (uint64_t)(ns + 0.5);
}

uint64_t garnet_vt_frame_budget_from_fps_ns(uint32_t fpsNum, uint32_t fpsDen) {
    if (!fpsNum || !fpsDen) return GARNET_VT_DEFAULT_FRAME_DUR_NS;
    return garnet_vt_frame_budget_ns((int64_t)fpsDen, (int32_t)(fpsNum > (uint32_t)INT32_MAX ? (uint32_t)INT32_MAX : fpsNum));
}

void garnet_vt_telemetry_init(struct garnet_vt_telemetry *telemetry, uint64_t frameBudgetNs) {
    if (!telemetry) return;
    *telemetry = (struct garnet_vt_telemetry){
        .frameBudgetNs = frameBudgetNs ? frameBudgetNs : GARNET_VT_DEFAULT_FRAME_DUR_NS,
    };
}

void garnet_vt_telemetry_update_budget(struct garnet_vt_telemetry *telemetry, uint64_t frameBudgetNs) {
    if (!telemetry || !frameBudgetNs) return;
    telemetry->frameBudgetNs = frameBudgetNs;
}

bool garnet_vt_telemetry_record(struct garnet_vt_telemetry *telemetry, uint64_t elapsedNs) {
    if (!telemetry) return false;
    const uint64_t budget = telemetry->frameBudgetNs ? telemetry->frameBudgetNs : GARNET_VT_DEFAULT_FRAME_DUR_NS;
    ++telemetry->totalFrames;
    telemetry->lastDecodeNs = elapsedNs;
    telemetry->totalDecodeNs += elapsedNs;
    if (elapsedNs > telemetry->maxDecodeNs) telemetry->maxDecodeNs = elapsedNs;
    if (elapsedNs > budget) {
        ++telemetry->slowFrames;
        return true;
    }
    return false;
}

static VkResult create_slot_cmd(const struct garnet_video_device *device, uint32_t family,
                                VkCommandPool *poolOut, VkCommandBuffer *cmdOut) {
    const VkCommandPoolCreateInfo poolInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family,
    };
    VkResult res = DeviceProc(vkCreateCommandPool)(device->device, &poolInfo, NULL, poolOut);
    if (res == VK_SUCCESS) {
        const VkCommandBufferAllocateInfo alloc = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = *poolOut,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        res = DeviceProc(vkAllocateCommandBuffers)(device->device, &alloc, cmdOut);
    }
    return res;
}

void garnet_vt_ring_destroy(const struct garnet_video_device *device, struct garnet_vt_ring *ring) {
    if (!device || !ring) return;
    PFN_vkDestroyCommandPool destroyPool = device->getDeviceProcAddr && device->device
        ? DeviceProc(vkDestroyCommandPool) : NULL;
    PFN_vkDestroySemaphore destroySem = device->getDeviceProcAddr && device->device
        ? DeviceProc(vkDestroySemaphore) : NULL;
    PFN_vkDestroyQueryPool destroyQuery = device->getDeviceProcAddr && device->device
        ? DeviceProc(vkDestroyQueryPool) : NULL;

    for (uint32_t i = 0; i < GARNET_VT_INFLIGHT_SLOTS; ++i) {
        struct garnet_vt_ring_slot *s = &ring->slots[i];
        if (s->feedback && destroyQuery) destroyQuery(device->device, s->feedback, NULL);
        garnet_vt_destroy_optimal_image(device, &s->optimal);
        garnet_vt_destroy_bitstream(device, &s->bitstream);
        if (s->timeline && destroySem) destroySem(device->device, s->timeline, NULL);
        if (s->transferPool && destroyPool) destroyPool(device->device, s->transferPool, NULL);
        if (s->videoPool && destroyPool) destroyPool(device->device, s->videoPool, NULL);
    }
    *ring = (struct garnet_vt_ring){0};
}

VkResult garnet_vt_ring_init(const struct garnet_video_device *device, bool encode,
                             const VkVideoProfileInfoKHR *encodeProfile,
                             struct garnet_vt_ring *ring) {
    if (!device || !device->device || !device->getDeviceProcAddr || !ring)
        return VK_ERROR_INITIALIZATION_FAILED;
    *ring = (struct garnet_vt_ring){ .device = *device, .encode = encode };
    garnet_vt_telemetry_init(&ring->telemetry, GARNET_VT_DEFAULT_FRAME_DUR_NS);

    if (!DeviceProc(vkCreateCommandPool) || !DeviceProc(vkDestroyCommandPool) ||
        !DeviceProc(vkAllocateCommandBuffers) || !DeviceProc(vkResetCommandPool) ||
        !DeviceProc(vkBeginCommandBuffer) || !DeviceProc(vkEndCommandBuffer) ||
        !DeviceProc(vkCreateSemaphore) || !DeviceProc(vkDestroySemaphore))
        return VK_ERROR_FEATURE_NOT_PRESENT;

    const VkSemaphoreTypeCreateInfo semType = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
    };
    const VkSemaphoreCreateInfo semInfo = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &semType,
    };
    VkResult res = VK_SUCCESS;
    for (uint32_t i = 0; res == VK_SUCCESS && i < GARNET_VT_INFLIGHT_SLOTS; ++i) {
        struct garnet_vt_ring_slot *s = &ring->slots[i];
        s->index = i;
        s->targetDpbSlot = -1;
        s->nextSignal = 1;
        res = DeviceProc(vkCreateSemaphore)(device->device, &semInfo, NULL, &s->timeline);
        if (res == VK_SUCCESS)
            res = create_slot_cmd(device, device->videoFamily, &s->videoPool, &s->videoCmd);
        if (res == VK_SUCCESS && device->graphicsQueue)
            res = create_slot_cmd(device, device->graphicsFamily, &s->transferPool, &s->transferCmd);
        if (res == VK_SUCCESS && encode && encodeProfile)
            res = garnet_vt_create_encode_feedback(device, encodeProfile, &s->feedback);
    }
    if (res != VK_SUCCESS) {
        garnet_vt_ring_destroy(device, ring);
        return res;
    }
    ring->nextFence = 1;
    return VK_SUCCESS;
}

VkResult garnet_vt_ring_ensure_bitstream(const struct garnet_video_device *device,
                                         const struct garnet_vt_session *session,
                                         const VkVideoProfileInfoKHR *profile,
                                         struct garnet_vt_ring_slot *slot,
                                         size_t bytes, size_t maxBytes) {
    if (!device || !session || !profile || !slot || !bytes || (maxBytes && bytes > maxBytes))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkDeviceSize align = session->bitstreamSizeAlignment ? session->bitstreamSizeAlignment : 1u;
    if (align > UINT32_MAX || bytes > UINT32_MAX)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkDeviceSize minAligned = (((VkDeviceSize)bytes + align - 1u) / align) * align;
    if (minAligned > UINT32_MAX)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (slot->bitstream.buffer && minAligned <= slot->bitstream.bytes) return VK_SUCCESS;
    const size_t minBytes = (size_t)minAligned;
    size_t want = minBytes <= SIZE_MAX / 2u ? minBytes * 2u : minBytes;
    if (maxBytes && want > maxBytes) want = maxBytes;
    if (want < bytes) want = bytes;
    struct garnet_vt_bitstream next = {0};
    VkResult res = garnet_vt_create_bitstream(device, session, profile, want, &next);
    if (res != VK_SUCCESS && want > bytes) {
        res = garnet_vt_create_bitstream(device, session, profile, bytes, &next);
    }
    if (res != VK_SUCCESS) return res;
    garnet_vt_destroy_bitstream(device, &slot->bitstream);
    slot->bitstream = next;
    return VK_SUCCESS;
}

VkResult garnet_vt_ring_ensure_optimal(const struct garnet_video_device *device,
                                       const VkVideoProfileInfoKHR *profile,
                                       VkExtent2D codedExtent, VkFormat format, bool toSurface,
                                       struct garnet_vt_ring_slot *slot) {
    if (!device || !profile || !slot) return VK_ERROR_INITIALIZATION_FAILED;
    if (slot->optimal.image && slot->optimal.format == format &&
        slot->optimal.extent.width == codedExtent.width &&
        slot->optimal.extent.height == codedExtent.height &&
        slot->optimal.toSurface == toSurface)
        return VK_SUCCESS;
    struct garnet_vt_optimal_image next = {0};
    const VkResult res = garnet_vt_create_optimal_image(device, profile, codedExtent, format, toSurface, &next);
    if (res != VK_SUCCESS) return res;
    garnet_vt_destroy_optimal_image(device, &slot->optimal);
    slot->optimal = next;
    return VK_SUCCESS;
}

VkResult garnet_vt_ring_prepare_surface(const struct garnet_video_device *device,
                                        struct garnet_vt_import_device *imports,
                                        struct garnet_vt_ring_slot *slot,
                                        const struct garnet_vt_surface *surface,
                                        VkExtent2D codedExtent, const VkVideoProfileInfoKHR *profile,
                                        bool toSurface) {
    if (!device || !imports || !slot || !surface || !slot->videoCmd || !slot->transferCmd || !device->graphicsQueue)
        return VK_ERROR_INITIALIZATION_FAILED;
    struct garnet_vt_plane planes[2];
    if (!garnet_vt_planes(&surface->layout, planes)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkResult res = garnet_vt_ring_ensure_optimal(device, profile, codedExtent, surface->layout.format, toSurface, slot);
    if (res != VK_SUCCESS) return res;

    slot->picture = (struct garnet_vt_surface_image){0};
    const VkImageLayout videoLayout = toSurface ? VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR
                                                : VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR;
    res = garnet_vt_record_image_transition(
        device, slot->transferCmd, slot->optimal.image,
        toSurface ? videoLayout : VK_IMAGE_LAYOUT_UNDEFINED,
        toSurface ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        toSurface ? VK_ACCESS_2_TRANSFER_READ_BIT : VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (res != VK_SUCCESS) return res;

    res = garnet_vt_prepare_frame(imports, surface, slot->optimal.image, slot->transferCmd,
                                  toSurface, &slot->picture.frame);
    if (res != VK_SUCCESS) return res;

    res = garnet_vt_record_image_transition(
        device, slot->videoCmd, slot->optimal.image,
        toSurface ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        videoLayout,
        VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
        toSurface ? VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR : VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR,
        toSurface ? VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR : VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR);
    if (res != VK_SUCCESS) {
        (void)garnet_vt_retire_frame(imports, &slot->picture.frame, 0);
        slot->picture = (struct garnet_vt_surface_image){0};
        return res;
    }

    slot->picture.optimal = &slot->optimal;
    slot->picture.resource = slot->optimal.resource;
    slot->downloadImage = slot->optimal.image;
    slot->usedStaging = slot->picture.frame.transfers.usesStaging;
    return VK_SUCCESS;
}

static VkResult advance_deferred_transfer(struct garnet_vt_ring *ring,
                                          struct garnet_vt_ring_slot *slot,
                                          struct garnet_vt_import_device *imports,
                                          uint64_t timeoutNs,
                                          bool nonBlocking) {
    if (!slot->transferPending) return VK_SUCCESS;
    if (!ring || !imports || !imports->proc || !imports->device || !slot->picture.frame.timeline)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkWaitSemaphores waitFn = (PFN_vkWaitSemaphores)imports->proc(imports->device, "vkWaitSemaphores");
    if (!waitFn) return VK_ERROR_INITIALIZATION_FAILED;

    const VkSemaphoreWaitInfo waitInfo = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1,
        .pSemaphores = &slot->picture.frame.timeline,
        .pValues = &slot->vcnSignalValue,
    };
    const uint64_t waitBudget = nonBlocking ? 0ull : (timeoutNs ? timeoutNs : GARNET_VT_DEFAULT_TIMEOUT_NS);
    const VkResult waited = waitFn(imports->device, &waitInfo, waitBudget);
    if (waited != VK_SUCCESS) return waited;

    const VkResult submitted = garnet_vt_submit_transfer_stage(&ring->device, &slot->picture.frame,
                                                               slot->timeline, slot->vcnSignalValue,
                                                               slot->signalValue);
    slot->transferPending = false;
    return submitted;
}

static VkResult retire_head_slot(struct garnet_vt_ring *ring, struct garnet_vt_import_device *imports,
                                 uint64_t timeoutNs, bool nonBlocking,
                                 garnet_vt_ring_complete_fn completeFn, void *ctx) {
    if (!ring || !imports || ring->inFlight == 0) return VK_SUCCESS;
    struct garnet_vt_ring_slot *slot = &ring->slots[ring->head];
    if (slot->state != GARNET_VT_SLOT_SUBMITTED && slot->state != GARNET_VT_SLOT_WEDGED)
        return VK_ERROR_INITIALIZATION_FAILED;

    if (slot->state == GARNET_VT_SLOT_SUBMITTED && slot->transferPending) {
        const VkResult adv = advance_deferred_transfer(ring, slot, imports, timeoutNs, nonBlocking);
        if (nonBlocking && adv == VK_TIMEOUT) return VK_TIMEOUT;
        if (adv != VK_SUCCESS) {
            slot->transferPending = false;
            slot->signalValue = slot->picture.frame.value;
            slot->state = GARNET_VT_SLOT_WEDGED;
            ring->poisoned = true;
            if (completeFn) completeFn(ctx, slot, adv);
            return adv;
        }
    }

    const VkResult retired = garnet_vt_retire_surface_image(imports, &slot->picture, nonBlocking ? 0 : timeoutNs);
    if (nonBlocking && retired == VK_TIMEOUT) return VK_TIMEOUT;

    if (retired == VK_SUCCESS) {
        const uint64_t nowNs = garnet_vt_monotonic_ns();
        const uint64_t elapsedNs = nowNs >= slot->submitNs ? nowNs - slot->submitNs : 0;
        if (slot->frameBudgetNs) garnet_vt_telemetry_update_budget(&ring->telemetry, slot->frameBudgetNs);
        (void)garnet_vt_telemetry_record(&ring->telemetry, elapsedNs);
    } else {
        slot->state = GARNET_VT_SLOT_WEDGED;
        ring->poisoned = true;
    }

    if (completeFn) completeFn(ctx, slot, retired);

    if (retired == VK_SUCCESS) {
        slot->state = GARNET_VT_SLOT_FREE;
        slot->vcnSignalValue = 0;
        slot->signalValue = 0;
        slot->fenceId = 0;
        slot->submitNs = 0;
        slot->downloadImage = VK_NULL_HANDLE;
        slot->targetDpbSlot = -1;
        slot->targetDpbMask = 0;
        slot->hasVideo = false;
        slot->hasTransfer = false;
        slot->transferPending = false;
        slot->usedStaging = false;
        slot->userData = NULL;
        ring->head = (ring->head + 1u) % GARNET_VT_INFLIGHT_SLOTS;
        --ring->inFlight;
    }
    return retired;
}

VkResult garnet_vt_ring_poll_completed(struct garnet_vt_ring *ring,
                                       struct garnet_vt_import_device *imports,
                                       garnet_vt_ring_complete_fn completeFn, void *ctx) {
    if (!ring || !imports) return VK_ERROR_INITIALIZATION_FAILED;
    while (ring->inFlight > 0) {
        const VkResult res = retire_head_slot(ring, imports, 0, true, completeFn, ctx);
        if (res == VK_TIMEOUT) break;
        if (res != VK_SUCCESS) return res;
    }
    /* Promote subsequent VCN-completed slots onto transfer queue in FIFO order without blocking. */
    for (uint32_t step = 0; step < ring->inFlight; ++step) {
        struct garnet_vt_ring_slot *slot = &ring->slots[(ring->head + step) % GARNET_VT_INFLIGHT_SLOTS];
        if (slot->state != GARNET_VT_SLOT_SUBMITTED) break;
        if (!slot->transferPending) continue;
        const VkResult res = advance_deferred_transfer(ring, slot, imports, 0, true);
        if (res == VK_TIMEOUT) break;
        if (res != VK_SUCCESS) {
            slot->transferPending = false;
            slot->signalValue = slot->picture.frame.value;
            slot->state = GARNET_VT_SLOT_WEDGED;
            ring->poisoned = true;
            if (completeFn) completeFn(ctx, slot, res);
            return res;
        }
    }
    return VK_SUCCESS;
}

VkResult garnet_vt_ring_retire_oldest(struct garnet_vt_ring *ring,
                                      struct garnet_vt_import_device *imports,
                                      uint64_t timeoutNs,
                                      garnet_vt_ring_complete_fn completeFn, void *ctx) {
    if (!ring || !imports) return VK_ERROR_INITIALIZATION_FAILED;
    if (ring->inFlight == 0) return VK_SUCCESS;
    return retire_head_slot(ring, imports, timeoutNs ? timeoutNs : GARNET_VT_DEFAULT_TIMEOUT_NS,
                            false, completeFn, ctx);
}

VkResult garnet_vt_ring_acquire_slot(const struct garnet_video_device *device,
                                     struct garnet_vt_ring *ring,
                                     struct garnet_vt_import_device *imports,
                                     bool video, bool transfer, uint64_t timeoutNs,
                                     garnet_vt_ring_complete_fn completeFn, void *ctx,
                                     struct garnet_vt_ring_slot **outSlot) {
    if (!device || !ring || !imports || !outSlot) return VK_ERROR_INITIALIZATION_FAILED;
    *outSlot = NULL;
    if (ring->poisoned) return VK_ERROR_DEVICE_LOST;

    VkResult res = garnet_vt_ring_poll_completed(ring, imports, completeFn, ctx);
    if (res != VK_SUCCESS) return res;

    if (ring->inFlight >= GARNET_VT_INFLIGHT_SLOTS) {
        res = garnet_vt_ring_retire_oldest(ring, imports, timeoutNs, completeFn, ctx);
        if (res != VK_SUCCESS) return res;
    }

    return garnet_vt_ring_begin_free_slot(device, ring, video, transfer, outSlot);
}

VkResult garnet_vt_ring_begin_free_slot(const struct garnet_video_device *device,
                                        struct garnet_vt_ring *ring, bool video, bool transfer,
                                        struct garnet_vt_ring_slot **outSlot) {
    *outSlot = NULL;
    if (ring->poisoned) return VK_ERROR_DEVICE_LOST;
    VkResult res = VK_SUCCESS;
    struct garnet_vt_ring_slot *slot = &ring->slots[ring->tail];
    if (slot->state != GARNET_VT_SLOT_FREE) return VK_ERROR_INITIALIZATION_FAILED;

    const VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (video) {
        res = DeviceProc(vkResetCommandPool)(device->device, slot->videoPool, 0);
        if (res == VK_SUCCESS) res = DeviceProc(vkBeginCommandBuffer)(slot->videoCmd, &begin);
    }
    if (res == VK_SUCCESS && transfer && slot->transferPool && slot->transferCmd) {
        res = DeviceProc(vkResetCommandPool)(device->device, slot->transferPool, 0);
        if (res == VK_SUCCESS) res = DeviceProc(vkBeginCommandBuffer)(slot->transferCmd, &begin);
    }
    if (res != VK_SUCCESS) return res;

    slot->state = GARNET_VT_SLOT_RECORDING;
    slot->picture = (struct garnet_vt_surface_image){0};
    slot->downloadImage = VK_NULL_HANDLE;
    slot->vcnSignalValue = 0;
    slot->signalValue = 0;
    slot->fenceId = 0;
    slot->targetDpbSlot = -1;
    slot->targetDpbMask = 0;
    slot->hasVideo = video;
    slot->hasTransfer = transfer && slot->transferCmd != VK_NULL_HANDLE;
    slot->transferPending = false;
    slot->usedStaging = false;
    slot->userData = NULL;
    *outSlot = slot;
    return VK_SUCCESS;
}

void garnet_vt_ring_abort_slot(struct garnet_vt_ring *ring,
                               struct garnet_vt_import_device *imports,
                               struct garnet_vt_ring_slot *slot) {
    if (!ring || !slot || slot->state != GARNET_VT_SLOT_RECORDING) return;
    if (imports) (void)garnet_vt_retire_surface_image(imports, &slot->picture, 0);
    slot->picture = (struct garnet_vt_surface_image){0};
    slot->downloadImage = VK_NULL_HANDLE;
    slot->vcnSignalValue = 0;
    slot->signalValue = 0;
    slot->fenceId = 0;
    slot->targetDpbSlot = -1;
    slot->targetDpbMask = 0;
    slot->hasVideo = false;
    slot->hasTransfer = false;
    slot->transferPending = false;
    slot->usedStaging = false;
    slot->userData = NULL;
    slot->state = GARNET_VT_SLOT_FREE;
}

VkResult garnet_vt_ring_submit_slot(const struct garnet_video_device *device,
                                    struct garnet_vt_ring *ring,
                                    struct garnet_vt_ring_slot *slot,
                                    bool hasVideo, bool hasTransfer,
                                    uint64_t frameBudgetNs,
                                    int32_t targetDpbSlot, uint16_t targetDpbMask,
                                    void *userData) {
    if (!device || !ring || !slot || slot->state != GARNET_VT_SLOT_RECORDING)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = VK_SUCCESS;
    if (slot->hasTransfer && slot->transferCmd)
        res = DeviceProc(vkEndCommandBuffer)(slot->transferCmd);
    if (res == VK_SUCCESS && slot->hasVideo && slot->videoCmd)
        res = DeviceProc(vkEndCommandBuffer)(slot->videoCmd);
    if (res != VK_SUCCESS) return res;

    const VkCommandBuffer videoCmd = hasVideo ? slot->videoCmd : VK_NULL_HANDLE;
    const uint64_t steps = (hasVideo ? 1ull : 0ull) + (hasTransfer && slot->picture.frame.transfers.count ? 1ull : 0ull);
    if (!steps) return VK_ERROR_INITIALIZATION_FAILED;

    res = garnet_vt_submit_frame(device, &slot->picture.frame, videoCmd, slot->timeline, slot->nextSignal);
    slot->nextSignal += steps;
    const uint64_t fenceId = ring->nextFence++;
    if (res != VK_SUCCESS) {
        ring->poisoned = true;
        if (slot->picture.frame.timeline) {
            /* Keep timeline handle on slot so wedged retirement queue tracks in-flight DMA safely. */
            slot->state = GARNET_VT_SLOT_WEDGED;
            slot->signalValue = slot->picture.frame.value;
            slot->fenceId = fenceId;
            slot->targetDpbSlot = targetDpbSlot;
            slot->targetDpbMask = targetDpbMask;
            slot->userData = userData;
            ring->tail = (ring->tail + 1u) % GARNET_VT_INFLIGHT_SLOTS;
            ++ring->inFlight;
        }
        return res;
    }

    slot->state = GARNET_VT_SLOT_SUBMITTED;
    slot->vcnSignalValue = 0;
    slot->signalValue = slot->picture.frame.value;
    slot->fenceId = fenceId;
    slot->submitNs = garnet_vt_monotonic_ns();
    slot->frameBudgetNs = frameBudgetNs ? frameBudgetNs : ring->telemetry.frameBudgetNs;
    slot->targetDpbSlot = targetDpbSlot;
    slot->targetDpbMask = targetDpbMask;
    slot->hasVideo = hasVideo;
    slot->hasTransfer = hasTransfer && slot->picture.frame.transfers.count != 0;
    slot->transferPending = false;
    slot->userData = userData;
    ring->tail = (ring->tail + 1u) % GARNET_VT_INFLIGHT_SLOTS;
    ++ring->inFlight;
    return VK_SUCCESS;
}

VkResult garnet_vt_ring_submit_slot_deferred(const struct garnet_video_device *device,
                                             struct garnet_vt_ring *ring,
                                             struct garnet_vt_ring_slot *slot,
                                             bool hasVideo, bool hasTransfer,
                                             uint64_t frameBudgetNs,
                                             int32_t targetDpbSlot, uint16_t targetDpbMask,
                                             void *userData) {
    if (!device || !ring || !slot || slot->state != GARNET_VT_SLOT_RECORDING)
        return VK_ERROR_INITIALIZATION_FAILED;
    const bool canDefer = hasVideo && hasTransfer &&
                          slot->picture.frame.toSurface &&
                          slot->picture.frame.transfers.count != 0u &&
                          slot->picture.frame.transfers.commands != VK_NULL_HANDLE;
    if (!canDefer) {
        return garnet_vt_ring_submit_slot(device, ring, slot, hasVideo, hasTransfer,
                                          frameBudgetNs, targetDpbSlot, targetDpbMask, userData);
    }

    VkResult res = VK_SUCCESS;
    if (slot->hasTransfer && slot->transferCmd)
        res = DeviceProc(vkEndCommandBuffer)(slot->transferCmd);
    if (res == VK_SUCCESS && slot->hasVideo && slot->videoCmd)
        res = DeviceProc(vkEndCommandBuffer)(slot->videoCmd);
    if (res != VK_SUCCESS) return res;

    if (slot->nextSignal == 0u || slot->nextSignal == UINT64_MAX)
        return VK_ERROR_INITIALIZATION_FAILED;
    const uint64_t vcnSignal = slot->nextSignal;
    const uint64_t transferSignal = vcnSignal + 1ull;

    res = garnet_vt_submit_video_stage(device, &slot->picture.frame, slot->videoCmd,
                                       slot->timeline, vcnSignal);
    slot->nextSignal += 2ull;
    const uint64_t fenceId = ring->nextFence++;
    if (res != VK_SUCCESS) {
        ring->poisoned = true;
        if (slot->picture.frame.timeline) {
            slot->state = GARNET_VT_SLOT_WEDGED;
            slot->vcnSignalValue = vcnSignal;
            slot->signalValue = vcnSignal;
            slot->transferPending = false;
            slot->fenceId = fenceId;
            slot->targetDpbSlot = targetDpbSlot;
            slot->targetDpbMask = targetDpbMask;
            slot->userData = userData;
            ring->tail = (ring->tail + 1u) % GARNET_VT_INFLIGHT_SLOTS;
            ++ring->inFlight;
        }
        return res;
    }

    slot->state = GARNET_VT_SLOT_SUBMITTED;
    slot->vcnSignalValue = vcnSignal;
    slot->signalValue = transferSignal;
    slot->transferPending = true;
    slot->fenceId = fenceId;
    slot->submitNs = garnet_vt_monotonic_ns();
    slot->frameBudgetNs = frameBudgetNs ? frameBudgetNs : ring->telemetry.frameBudgetNs;
    slot->targetDpbSlot = targetDpbSlot;
    slot->targetDpbMask = targetDpbMask;
    slot->hasVideo = true;
    slot->hasTransfer = true;
    slot->userData = userData;
    ring->tail = (ring->tail + 1u) % GARNET_VT_INFLIGHT_SLOTS;
    ++ring->inFlight;
    return VK_SUCCESS;
}

void garnet_vt_ring_commit_deferred_transfer(struct garnet_vt_ring *ring,
                                             struct garnet_vt_ring_slot *slot,
                                             VkResult submitResult) {
    if (!ring || !slot || !slot->transferPending) return;
    slot->transferPending = false;
    if (submitResult == VK_SUCCESS) {
        slot->picture.frame.timeline = slot->timeline;
        slot->picture.frame.value = slot->signalValue;
        slot->picture.frame.transferSubmitted = true;
    } else if (submitResult == VK_ERROR_DEVICE_LOST) {
        slot->picture.frame.timeline = slot->timeline;
        slot->picture.frame.value = slot->signalValue;
        slot->picture.frame.transferSubmitted = false;
        slot->state = GARNET_VT_SLOT_WEDGED;
        ring->poisoned = true;
    } else {
        slot->picture.frame.transferSubmitted = false;
        ring->poisoned = true;
    }
}

void garnet_vt_ring_cancel_deferred_transfer(struct garnet_vt_ring_slot *slot) {
    if (!slot || !slot->transferPending) return;
    slot->transferPending = false;
    slot->signalValue = slot->vcnSignalValue;
    slot->picture.frame.transferSubmitted = false;
}

VkResult garnet_vt_ring_drain(struct garnet_vt_ring *ring,
                              struct garnet_vt_import_device *imports,
                              uint64_t timeoutNs,
                              garnet_vt_ring_complete_fn completeFn, void *ctx) {
    if (!ring || !imports) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult firstError = VK_SUCCESS;
    while (ring->inFlight > 0) {
        const VkResult res = retire_head_slot(ring, imports, timeoutNs ? timeoutNs : GARNET_VT_DEFAULT_TIMEOUT_NS,
                                              false, completeFn, ctx);
        if (res != VK_SUCCESS) {
            if (firstError == VK_SUCCESS) firstError = res;
            break;
        }
    }
    return firstError;
}

bool garnet_vt_ring_try_retire_all(struct garnet_vt_ring *ring,
                                   struct garnet_vt_import_device *imports,
                                   garnet_vt_ring_complete_fn completeFn, void *ctx) {
    if (!ring || !imports) return true;
    for (uint32_t step = 0; step < ring->inFlight; ++step) {
        struct garnet_vt_ring_slot *slot = &ring->slots[(ring->head + step) % GARNET_VT_INFLIGHT_SLOTS];
        if (slot->transferPending) garnet_vt_ring_cancel_deferred_transfer(slot);
    }
    while (ring->inFlight > 0) {
        const VkResult res = retire_head_slot(ring, imports, 0, true, completeFn, ctx);
        if (res != VK_SUCCESS) return false;
    }
    return true;
}

VkResult garnet_vt_ring_flush_video_step(const struct garnet_video_device *device,
                                         struct garnet_vt_import_device *imports,
                                         struct garnet_vt_ring *ring,
                                         struct garnet_vt_ring_slot *slot,
                                         struct garnet_vt_surface_image *pendingStep,
                                         uint64_t timeoutNs) {
    if (!device || !imports || !ring || !slot || !pendingStep ||
        slot->state != GARNET_VT_SLOT_RECORDING || !slot->hasVideo || !slot->videoCmd)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = DeviceProc(vkEndCommandBuffer)(slot->videoCmd);
    if (res != VK_SUCCESS) return res;
    *pendingStep = (struct garnet_vt_surface_image){0};
    res = garnet_vt_submit_frame(device, &pendingStep->frame, slot->videoCmd, slot->timeline, slot->nextSignal);
    slot->nextSignal += 1u;
    if (res != VK_SUCCESS) {
        ring->poisoned = true;
        return res;
    }
    const VkResult retired = garnet_vt_retire_surface_image(
        imports, pendingStep, timeoutNs ? timeoutNs : GARNET_VT_DEFAULT_TIMEOUT_NS);
    if (retired != VK_SUCCESS) {
        ring->poisoned = true;
        return retired;
    }
    res = DeviceProc(vkResetCommandPool)(device->device, slot->videoPool, 0);
    if (res == VK_SUCCESS) {
        const VkCommandBufferBeginInfo begin = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        res = DeviceProc(vkBeginCommandBuffer)(slot->videoCmd, &begin);
    }
    if (res != VK_SUCCESS) ring->poisoned = true;
    return res;
}

bool garnet_vt_ring_has_inflight_staging(const struct garnet_vt_ring *ring) {
    if (!ring) return false;
    for (uint32_t i = 0; i < GARNET_VT_INFLIGHT_SLOTS; ++i) {
        if ((ring->slots[i].state == GARNET_VT_SLOT_SUBMITTED ||
             ring->slots[i].state == GARNET_VT_SLOT_WEDGED) &&
            ring->slots[i].usedStaging)
            return true;
    }
    return false;
}

bool garnet_vt_ring_has_inflight_image(const struct garnet_vt_ring *ring, VkImage image) {
    if (!ring || !image) return false;
    for (uint32_t i = 0; i < GARNET_VT_INFLIGHT_SLOTS; ++i) {
        if ((ring->slots[i].state == GARNET_VT_SLOT_SUBMITTED ||
             ring->slots[i].state == GARNET_VT_SLOT_WEDGED) &&
            ring->slots[i].downloadImage == image)
            return true;
    }
    return false;
}

bool garnet_vt_ring_has_write_conflict(const struct garnet_vt_ring *ring,
                                       bool forceDrain,
                                       uint32_t writtenMask,
                                       const struct garnet_vt_optimal_image *images,
                                       uint32_t imageCount) {
    if (!ring || ring->inFlight == 0u) return false;
    if (forceDrain) return true;
    if (!writtenMask || !images) return false;
    for (uint32_t i = 0u; i < imageCount && i < 32u; ++i) {
        if ((writtenMask & (1u << i)) && images[i].image &&
            garnet_vt_ring_has_inflight_image(ring, images[i].image))
            return true;
    }
    return false;
}

/* ---------- Async Wedged-Session Teardown Queue ---------- */

static void retire_cond_wait_us(pthread_cond_t *cond, pthread_mutex_t *lock, uint32_t us) {
    if (!us) us = 10000u;
#ifdef __APPLE__
    struct timespec rel = {
        .tv_sec = (time_t)(us / 1000000u),
        .tv_nsec = (long)((us % 1000000u) * 1000u),
    };
    pthread_cond_timedwait_relative_np(cond, lock, &rel);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t totalNs = (uint64_t)ts.tv_nsec + (uint64_t)us * 1000ull;
    ts.tv_sec += (time_t)(totalNs / 1000000000ull);
    ts.tv_nsec = (long)(totalNs % 1000000000ull);
    pthread_cond_timedwait(cond, lock, &ts);
#endif
}

static void *retire_worker_main(void *arg) {
    struct garnet_vt_retire_queue *q = arg;
    for (;;) {
        pthread_mutex_lock(&q->lock);
        while (!q->stopping && !q->head)
            pthread_cond_wait(&q->cond, &q->lock);
        if (q->stopping) {
            pthread_mutex_unlock(&q->lock);
            return NULL;
        }
        /* Detach current batch to poll outside q->lock so enqueue never stalls. */
        struct garnet_vt_retire_entry *batch = q->head;
        q->head = q->tail = NULL;
        pthread_mutex_unlock(&q->lock);

        struct garnet_vt_retire_entry *requeueHead = NULL;
        struct garnet_vt_retire_entry *requeueTail = NULL;
        uint64_t retiredNow = 0;

        while (batch) {
            struct garnet_vt_retire_entry *cur = batch;
            batch = cur->next;
            cur->next = NULL;
            const bool ready = !cur->poll || cur->poll(cur->session);
            if (ready) {
                if (cur->destroy) cur->destroy(cur->session);
                free(cur);
                ++retiredNow;
            } else {
                if (requeueTail) requeueTail->next = cur;
                else requeueHead = cur;
                requeueTail = cur;
            }
        }

        pthread_mutex_lock(&q->lock);
        if (retiredNow) {
            q->retiredCount += retiredNow;
            q->pendingCount = q->pendingCount >= retiredNow ? q->pendingCount - (size_t)retiredNow : 0;
        }
        if (requeueHead) {
            if (q->tail) q->tail->next = requeueHead;
            else q->head = requeueHead;
            q->tail = requeueTail;
        }
        if (!q->stopping && q->head)
            retire_cond_wait_us(&q->cond, &q->lock, q->pollIntervalUs);
        pthread_mutex_unlock(&q->lock);
    }
}

bool garnet_vt_retire_queue_init(struct garnet_vt_retire_queue *q, uint32_t pollIntervalUs) {
    if (!q) return false;
    memset(q, 0, sizeof(*q));
    if (pthread_mutex_init(&q->lock, NULL) != 0) return false;
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) != 0) {
        pthread_mutex_destroy(&q->lock);
        return false;
    }
#ifndef __APPLE__
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
    const int rc = pthread_cond_init(&q->cond, &attr);
    pthread_condattr_destroy(&attr);
    if (rc != 0) {
        pthread_mutex_destroy(&q->lock);
        return false;
    }
    q->pollIntervalUs = pollIntervalUs ? pollIntervalUs : 10000u;
    q->initialized = true;
    return true;
}

bool garnet_vt_retire_queue_enqueue(struct garnet_vt_retire_queue *q, void *session,
                                    garnet_vt_retire_poll_fn pollFn,
                                    garnet_vt_retire_destroy_fn destroyFn) {
    if (!q || !q->initialized || !session || !destroyFn) return false;
    struct garnet_vt_retire_entry *entry = calloc(1, sizeof(*entry));
    if (!entry) return false;
    entry->session = session;
    entry->poll = pollFn;
    entry->destroy = destroyFn;

    pthread_mutex_lock(&q->lock);
    if (q->stopping) {
        pthread_mutex_unlock(&q->lock);
        free(entry);
        return false;
    }
    if (!q->threadStarted) {
        if (pthread_create(&q->thread, NULL, retire_worker_main, q) != 0) {
            pthread_mutex_unlock(&q->lock);
            free(entry);
            return false;
        }
        q->threadStarted = true;
    }
    if (q->tail) q->tail->next = entry;
    else q->head = entry;
    q->tail = entry;
    ++q->pendingCount;
    pthread_cond_signal(&q->cond);
    pthread_mutex_unlock(&q->lock);
    return true;
}

size_t garnet_vt_retire_queue_pending(struct garnet_vt_retire_queue *q) {
    if (!q || !q->initialized) return 0;
    pthread_mutex_lock(&q->lock);
    const size_t n = q->pendingCount;
    pthread_mutex_unlock(&q->lock);
    return n;
}

uint64_t garnet_vt_retire_queue_retired(struct garnet_vt_retire_queue *q) {
    if (!q || !q->initialized) return 0;
    pthread_mutex_lock(&q->lock);
    const uint64_t n = q->retiredCount;
    pthread_mutex_unlock(&q->lock);
    return n;
}

void garnet_vt_retire_queue_shutdown(struct garnet_vt_retire_queue *q, bool destroyRemaining) {
    if (!q || !q->initialized) return;
    pthread_mutex_lock(&q->lock);
    q->stopping = true;
    const bool join = q->threadStarted;
    pthread_cond_broadcast(&q->cond);
    pthread_mutex_unlock(&q->lock);
    if (join) pthread_join(q->thread, NULL);

    struct garnet_vt_retire_entry *cur = q->head;
    while (cur) {
        struct garnet_vt_retire_entry *next = cur->next;
        if (destroyRemaining && cur->destroy) cur->destroy(cur->session);
        free(cur);
        cur = next;
    }
    pthread_cond_destroy(&q->cond);
    pthread_mutex_destroy(&q->lock);
    memset(q, 0, sizeof(*q));
}

static pthread_once_t g_retire_once = PTHREAD_ONCE_INIT;
static struct garnet_vt_retire_queue g_retire_queue;

static void init_global_retire_queue(void) {
    garnet_vt_retire_queue_init(&g_retire_queue, 10000u);
}

struct garnet_vt_retire_queue *garnet_vt_global_retire_queue(void) {
    pthread_once(&g_retire_once, init_global_retire_queue);
    return &g_retire_queue;
}
