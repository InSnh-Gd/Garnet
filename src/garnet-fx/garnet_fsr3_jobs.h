#ifndef GARNET_FSR3_JOBS_H
#define GARNET_FSR3_JOBS_H

#include <FidelityFX/host/ffx_interface.h>
#include <vulkan/vulkan_core.h>

#include <cstring>
#include <deque>
#include <new>
#include <vector>

class garnet_fsr3_jobs {
public:
    void attach(FfxInterface &interface) {
        interface.scratchBuffer = this;
        interface.scratchBufferSize = sizeof(*this);
        interface.fpStageConstantBufferDataFunc = stage;
        interface.fpScheduleGpuJob = schedule;
    }

    template <typename Recorder>
    VkResult record(Recorder recorder) {
        for (const auto &job : jobs_) {
            if (status_ != VK_SUCCESS) break;
            status_ = recorder(job);
        }
        jobs_.clear();
        return status_;
    }

    void reset() {
        jobs_.clear();
        constants_.clear();
        constant_bytes_ = 0;
        status_ = VK_SUCCESS;
    }

private:
    static constexpr size_t max_constant_bytes = 256 * 1024;
    std::vector<FfxGpuJobDescription> jobs_;
    std::deque<std::vector<uint32_t>> constants_;
    size_t constant_bytes_ = 0;
    VkResult status_ = VK_SUCCESS;

    FfxErrorCode fail(VkResult result) {
        status_ = result;
        return FFX_ERROR_BACKEND_API_ERROR;
    }

    static FfxErrorCode stage(FfxInterface *interface, void *data, FfxUInt32 size, FfxConstantBuffer *out) {
        auto &queue = *static_cast<garnet_fsr3_jobs *>(interface->scratchBuffer);
        if (queue.status_ != VK_SUCCESS) return FFX_ERROR_BACKEND_API_ERROR;
        if (!data || !out || !size || size % sizeof(uint32_t)) return queue.fail(VK_ERROR_INITIALIZATION_FAILED);
        if (size > max_constant_bytes - queue.constant_bytes_) return queue.fail(VK_ERROR_OUT_OF_HOST_MEMORY);
        try {
            const uint32_t words = size / sizeof(uint32_t);
            auto &stored = queue.constants_.emplace_back(words);
            std::memcpy(stored.data(), data, size);
            *out = {words, stored.data()};
            queue.constant_bytes_ += size;
            return FFX_OK;
        } catch (const std::bad_alloc &) {
            return queue.fail(VK_ERROR_OUT_OF_HOST_MEMORY);
        }
    }

    static FfxErrorCode schedule(FfxInterface *interface, const FfxGpuJobDescription *job) {
        auto &queue = *static_cast<garnet_fsr3_jobs *>(interface->scratchBuffer);
        if (queue.status_ != VK_SUCCESS) return FFX_ERROR_BACKEND_API_ERROR;
        if (!job) return queue.fail(VK_ERROR_INITIALIZATION_FAILED);
        if (queue.jobs_.size() == FFX_MAX_GPU_JOBS) return queue.fail(VK_ERROR_OUT_OF_HOST_MEMORY);
        try {
            queue.jobs_.push_back(*job);
            return FFX_OK;
        } catch (const std::bad_alloc &) {
            return queue.fail(VK_ERROR_OUT_OF_HOST_MEMORY);
        }
    }
};

#endif
