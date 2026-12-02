#include "garnet_fsr3_backend.h"
#include "garnet_fsr3_jobs.h"

#include <api/internal/ffx_util.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>

#define FSR3_DEVICE_PROCS(X) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) X(vkAllocateMemory) X(vkFreeMemory) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkCreateSampler) X(vkDestroySampler) X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyBuffer) X(vkCmdClearColorImage) X(vkCmdFillBuffer)

namespace {

struct image_format {
    FfxApiSurfaceFormat ffx;
    VkFormat vk;
    uint32_t bytes;
    bool integer;
};

constexpr image_format formats[] = {
    {FFX_API_SURFACE_FORMAT_R8_UNORM, VK_FORMAT_R8_UNORM, 1, false},
    {FFX_API_SURFACE_FORMAT_R8_UINT, VK_FORMAT_R8_UINT, 1, true},
    {FFX_API_SURFACE_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_UNORM, 2, false},
    {FFX_API_SURFACE_FORMAT_R16_FLOAT, VK_FORMAT_R16_SFLOAT, 2, false},
    {FFX_API_SURFACE_FORMAT_R16_SNORM, VK_FORMAT_R16_SNORM, 2, false},
    {FFX_API_SURFACE_FORMAT_R16_UNORM, VK_FORMAT_R16_UNORM, 2, false},
    {FFX_API_SURFACE_FORMAT_R16G16_FLOAT, VK_FORMAT_R16G16_SFLOAT, 4, false},
    {FFX_API_SURFACE_FORMAT_R16G16_SINT, VK_FORMAT_R16G16_SINT, 4, true},
    {FFX_API_SURFACE_FORMAT_R32_FLOAT, VK_FORMAT_R32_SFLOAT, 4, false},
    {FFX_API_SURFACE_FORMAT_R32_UINT, VK_FORMAT_R32_UINT, 4, true},
    {FFX_API_SURFACE_FORMAT_R32G32_FLOAT, VK_FORMAT_R32G32_SFLOAT, 8, false},
    {FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, 4, false},
    {FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB, 4, false},
    {FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM, 4, false},
    {FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB, 4, false},
    {FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT, VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4, false},
    {FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4, false},
    {FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, 8, false},
    {FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, 16, false},
};

const image_format *find_format(uint32_t format) {
    for (const auto &entry : formats) if (static_cast<uint32_t>(entry.ffx) == format) return &entry;
    return nullptr;
}

struct fsr_resource {
    FfxApiResourceDescription description{};
    garnet_fx_image_t image{};
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    std::array<VkImageView, 32> storage{};
    std::vector<uint8_t> initialization;
    bool borrowed = false;
    bool initialized = false;
};

struct fsr_kernel {
    garnet_fsr3_kernel *handle{};
    garnet_fsr3_shader_selection shader{};
};

}  // namespace

struct garnet_fsr3_backend {
    garnet_fx_vk_host_t host;
    garnet_fsr3_shader_source shaders;
    uint32_t optical_search_wave;
    VkPhysicalDeviceMemoryProperties memory{};
    PFN_vkGetPhysicalDeviceImageFormatProperties image_properties{};
#define DECLARE_PROC(name) PFN_##name name{};
    FSR3_DEVICE_PROCS(DECLARE_PROC)
#undef DECLARE_PROC
    std::array<std::unique_ptr<fsr_resource>, 512> resources{};
    std::array<fsr_kernel, 32> kernels{};
    VkSampler samplers[2]{};
    garnet_fsr3_jobs jobs;
    garnet_fsr3_encode_info encode{};
    VkResult error = VK_SUCCESS;

    garnet_fsr3_backend(const garnet_fx_vk_host_t &vk, garnet_fsr3_shader_source source, uint32_t wave)
        : host(vk), shaders(source), optical_search_wave(wave) {}
    ~garnet_fsr3_backend();

    FfxErrorCode report(VkResult result) {
        if (result == VK_SUCCESS) return FFX_OK;
        if (error == VK_SUCCESS) error = result;
        return FFX_ERROR_BACKEND_API_ERROR;
    }
    fsr_resource *find(FfxResourceInternal resource) const {
        const auto index = static_cast<uint32_t>(resource.internalIndex);
        return index < resources.size() ? resources[index].get() : nullptr;
    }
    FfxApiResource exported(FfxResourceInternal resource) const {
        auto *found = find(resource);
        if (!found || !found->image.image) return {};
        FfxApiResource external{};
        external.resource = &found->image;
        external.description = found->description;
        external.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
        return external;
    }
    size_t free_slot() const {
        size_t slot = 2;
        while (slot < resources.size() && resources[slot]) slot += 2;
        return slot;
    }
    VkResult allocate(const VkMemoryRequirements &, VkDeviceMemory *);
    VkResult create(const FfxCreateResourceDescription &, FfxResourceInternal &);
    void release(fsr_resource &);
    VkResult prepare(fsr_resource &);
    VkResult run(const FfxGpuJobDescription &);
    void barrier() const;
};

VkResult garnet_fsr3_backend::allocate(const VkMemoryRequirements &requirements, VkDeviceMemory *out) {
    for (uint32_t index = 0; index < memory.memoryTypeCount; ++index) {
        if (!(requirements.memoryTypeBits & (1u << index)) ||
            !(memory.memoryTypes[index].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
        VkMemoryAllocateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        info.allocationSize = requirements.size;
        info.memoryTypeIndex = index;
        return vkAllocateMemory(host.device, &info, nullptr, out);
    }
    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

void garnet_fsr3_backend::release(fsr_resource &resource) {
    if (resource.borrowed) return;
    for (const auto view : resource.storage) if (view) vkDestroyImageView(host.device, view, nullptr);
    if (resource.image.view) vkDestroyImageView(host.device, resource.image.view, nullptr);
    if (resource.image.image) vkDestroyImage(host.device, resource.image.image, nullptr);
    if (resource.buffer) vkDestroyBuffer(host.device, resource.buffer, nullptr);
    if (resource.memory) vkFreeMemory(host.device, resource.memory, nullptr);
}

garnet_fsr3_backend::~garnet_fsr3_backend() {
    for (const auto &kernel : kernels) garnet_fsr3_kernel_destroy(kernel.handle);
    for (const auto sampler : samplers) if (sampler) vkDestroySampler(host.device, sampler, nullptr);
    for (const auto &resource : resources) if (resource) release(*resource);
}

VkResult garnet_fsr3_backend::create(const FfxCreateResourceDescription &source, FfxResourceInternal &out) {
    out = {};
    const size_t slot = free_slot();
    if (slot == resources.size()) return VK_ERROR_TOO_MANY_OBJECTS;
    const auto &desc = source.resourceDescription;
    auto resource = std::unique_ptr<fsr_resource>(new (std::nothrow) fsr_resource);
    if (!resource) return VK_ERROR_OUT_OF_HOST_MEMORY;
    resource->description = desc;
    VkResult result;
    if (desc.type == FFX_API_RESOURCE_TYPE_BUFFER) {
        if (!desc.size || desc.size % 4) return VK_ERROR_INITIALIZATION_FAILED;
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = desc.size;
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        result = vkCreateBuffer(host.device, &info, nullptr, &resource->buffer);
        if (result == VK_SUCCESS) {
            VkMemoryRequirements requirements;
            vkGetBufferMemoryRequirements(host.device, resource->buffer, &requirements);
            result = allocate(requirements, &resource->memory);
        }
        if (result == VK_SUCCESS) result = vkBindBufferMemory(host.device, resource->buffer, resource->memory, 0);
    } else {
        const auto *format = find_format(desc.format);
        if (!format || desc.type != FFX_API_RESOURCE_TYPE_TEXTURE2D || !desc.width || !desc.height || desc.depth != 1)
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        const bool writable = desc.usage & FFX_API_RESOURCE_USAGE_UAV;
        uint32_t max_levels = 1;
        for (uint32_t extent = desc.width > desc.height ? desc.width : desc.height; extent > 1; extent >>= 1) ++max_levels;
        const uint32_t levels = desc.mipCount ? desc.mipCount : max_levels;
        if (levels > max_levels) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
            (writable ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
        VkImageFormatProperties properties{};
        result = image_properties(host.physical_device, format->vk, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0, &properties);
        if (result != VK_SUCCESS) return result;
        if (desc.width > properties.maxExtent.width || desc.height > properties.maxExtent.height || levels > properties.maxMipLevels)
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        resource->description.mipCount = levels;
        resource->image.extent = {desc.width, desc.height};
        resource->image.format = format->vk;
        VkImageCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format->vk;
        info.extent = {desc.width, desc.height, 1};
        info.mipLevels = levels;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = usage;
        result = vkCreateImage(host.device, &info, nullptr, &resource->image.image);
        if (result == VK_SUCCESS) {
            VkMemoryRequirements requirements;
            vkGetImageMemoryRequirements(host.device, resource->image.image, &requirements);
            result = allocate(requirements, &resource->memory);
        }
        if (result == VK_SUCCESS) result = vkBindImageMemory(host.device, resource->image.image, resource->memory, 0);
        VkImageViewCreateInfo view{};
        view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view.image = resource->image.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format->vk;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
        if (result == VK_SUCCESS) result = vkCreateImageView(host.device, &view, nullptr, &resource->image.view);
        if (writable && levels > 1) {
            view.subresourceRange.levelCount = 1;
            for (uint32_t level = 0; result == VK_SUCCESS && level < levels; ++level) {
                view.subresourceRange.baseMipLevel = level;
                result = vkCreateImageView(host.device, &view, nullptr, &resource->storage[level]);
            }
        }
    }

    const auto &initial = source.initData;
    if (result == VK_SUCCESS && initial.size) {
        const uint64_t expected = resource->buffer ? desc.size : static_cast<uint64_t>(desc.width) * desc.height * find_format(desc.format)->bytes;
        if (initial.size != expected || (resource->image.image && resource->description.mipCount != 1) ||
            (initial.type != FFX_RESOURCE_INIT_DATA_TYPE_VALUE &&
             (initial.type != FFX_RESOURCE_INIT_DATA_TYPE_BUFFER || !initial.buffer))) {
            result = VK_ERROR_INITIALIZATION_FAILED;
        } else {
            try {
                resource->initialization.resize(initial.size);
                if (initial.type == FFX_RESOURCE_INIT_DATA_TYPE_VALUE)
                    std::memset(resource->initialization.data(), initial.value, initial.size);
                else
                    std::memcpy(resource->initialization.data(), initial.buffer, initial.size);
            } catch (const std::bad_alloc &) {
                result = VK_ERROR_OUT_OF_HOST_MEMORY;
            }
        }
    }
    if (result != VK_SUCCESS) {
        release(*resource);
        return result;
    }
    resources[slot] = std::move(resource);
    out.internalIndex = static_cast<int32_t>(slot);
    return VK_SUCCESS;
}

void garnet_fsr3_backend::barrier() const {
    VkMemoryBarrier memory_barrier{};
    memory_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    memory_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    memory_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    vkCmdPipelineBarrier(encode.command, stages, stages, 0, 1, &memory_barrier, 0, nullptr, 0, nullptr);
}

VkResult garnet_fsr3_backend::prepare(fsr_resource &resource) {
    if (resource.borrowed || resource.initialized) return VK_SUCCESS;
    VkDescriptorBufferInfo input{};
    if (!resource.initialization.empty()) {
        const VkResult result = encode.upload(encode.context, resource.initialization.data(), resource.initialization.size(), &input);
        if (result != VK_SUCCESS) return result;
    }
    if (resource.image.image) {
        const auto &image = resource.image;
        VkImageMemoryBarrier transition{};
        transition.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        transition.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        transition.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        transition.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        transition.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        transition.image = image.image;
        transition.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, resource.description.mipCount, 0, 1};
        vkCmdPipelineBarrier(encode.command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &transition);
        resource.image.layout = VK_IMAGE_LAYOUT_GENERAL;
        if (input.buffer) {
            VkBufferImageCopy copy{};
            copy.bufferOffset = input.offset;
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {image.extent.width, image.extent.height, 1};
            vkCmdCopyBufferToImage(encode.command, input.buffer, image.image, image.layout, 1, &copy);
        }
    } else if (input.buffer) {
        const VkBufferCopy copy{input.offset, 0, resource.initialization.size()};
        vkCmdCopyBuffer(encode.command, input.buffer, resource.buffer, 1, &copy);
    }
    if (input.buffer) barrier();
    resource.initialized = true;
    return VK_SUCCESS;
}

VkResult garnet_fsr3_backend::run(const FfxGpuJobDescription &job) {
    switch (job.jobType) {
    case FFX_GPU_JOB_COMPUTE: {
        const garnet_fsr3_job_resources bindings{
            this,
            [](void *context, const garnet_fsr3_binding &binding, FfxResourceInternal handle, uint32_t mip, garnet_fx_image_t *out) {
                auto &backend = *static_cast<garnet_fsr3_backend *>(context);
                auto *resource = backend.find(handle);
                if (!resource || !resource->image.image) return VK_ERROR_INITIALIZATION_FAILED;
                const bool write = binding.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                if (write && !(resource->description.usage & FFX_API_RESOURCE_USAGE_UAV)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
                if (write && !resource->borrowed) mip = std::min(mip, resource->description.mipCount - 1);
                if (mip >= resource->description.mipCount) return VK_ERROR_INITIALIZATION_FAILED;
                VkResult result = backend.prepare(*resource);
                if (result != VK_SUCCESS) return result;
                *out = resource->image;
                if (write && resource->storage[mip]) out->view = resource->storage[mip];
                return VK_SUCCESS;
            },
            [](void *context, const garnet_fsr3_binding &, FfxResourceInternal handle, uint32_t offset, uint32_t range, VkDescriptorBufferInfo *out) {
                auto &backend = *static_cast<garnet_fsr3_backend *>(context);
                auto *resource = backend.find(handle);
                if (!resource || !resource->buffer || offset >= resource->description.size || range > resource->description.size - offset)
                    return VK_ERROR_INITIALIZATION_FAILED;
                VkResult result = backend.prepare(*resource);
                if (result != VK_SUCCESS) return result;
                *out = {resource->buffer, offset, range ? range : resource->description.size - offset};
                return VK_SUCCESS;
            },
            [](void *context, const garnet_fsr3_binding &, const void *data, size_t bytes, VkDescriptorBufferInfo *out) {
                auto &backend = *static_cast<garnet_fsr3_backend *>(context);
                return backend.encode.upload(backend.encode.context, data, bytes, out);
            },
            {samplers[0], samplers[1]},
        };
        const VkResult result = garnet_fsr3_record_job(encode.command, job.computeJobDescriptor, bindings, encode.allocate_set, encode.context);
        if (result != VK_SUCCESS) return result;
        if (shaders.recorded && job.computeJobDescriptor.pipeline) {
            for (const auto &kernel : kernels) {
                if (kernel.handle != job.computeJobDescriptor.pipeline->pipeline) continue;
                shaders.recorded(shaders.context, kernel.shader.path);
                break;
            }
        }
        break;
    }
    case FFX_GPU_JOB_CLEAR_FLOAT: {
        const auto &clear = job.clearJobDescriptor;
        auto *resource = find(clear.target);
        if (!resource || resource->borrowed) return VK_ERROR_INITIALIZATION_FAILED;
        const VkResult result = prepare(*resource);
        if (result != VK_SUCCESS) return result;
        if (resource->buffer) {
            if (!std::isfinite(clear.color[0]) || clear.color[0] < 0 || double(clear.color[0]) > UINT32_MAX)
                return VK_ERROR_INITIALIZATION_FAILED;
            vkCmdFillBuffer(encode.command, resource->buffer, 0, VK_WHOLE_SIZE, static_cast<uint32_t>(clear.color[0]));
        } else {
            VkClearColorValue color{};
            const auto *format = find_format(resource->description.format);
            if (format->vk == VK_FORMAT_R32_UINT) {
                std::memcpy(color.uint32, clear.color, sizeof color.uint32);
            } else if (format->integer) {
                for (float component : clear.color) if (component != 0.f) return VK_ERROR_FORMAT_NOT_SUPPORTED;
            } else {
                std::memcpy(color.float32, clear.color, sizeof color.float32);
            }
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, resource->description.mipCount, 0, 1};
            vkCmdClearColorImage(encode.command, resource->image.image, resource->image.layout, &color, 1, &range);
        }
        break;
    }
    case FFX_GPU_JOB_BARRIER:
        break;
    case FFX_GPU_JOB_DISCARD:
        return VK_SUCCESS;
    default:
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    barrier();
    return VK_SUCCESS;
}

garnet_fsr3_backend *garnet_fsr3_backend_create(const garnet_fx_vk_host_t &host, garnet_fsr3_shader_source shaders, uint32_t wave) {
    if (!host.instance || !host.physical_device || !host.device || !host.get_device_proc_addr ||
        !host.get_instance_proc_addr || !shaders.load_verified) return nullptr;
    try {
        auto backend = std::make_unique<garnet_fsr3_backend>(host, shaders, wave);
        auto get_memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            host.get_instance_proc_addr(host.instance, "vkGetPhysicalDeviceMemoryProperties"));
        backend->image_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties>(
            host.get_instance_proc_addr(host.instance, "vkGetPhysicalDeviceImageFormatProperties"));
        if (!get_memory || !backend->image_properties) return nullptr;
        get_memory(host.physical_device, &backend->memory);
#define LOAD_PROC(name) backend->name = reinterpret_cast<PFN_##name>(host.get_device_proc_addr(host.device, #name)); if (!backend->name) return nullptr;
        FSR3_DEVICE_PROCS(LOAD_PROC)
#undef LOAD_PROC
        for (unsigned index = 0; index < 2; ++index) {
            VkSamplerCreateInfo sampler{};
            sampler.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
            sampler.minFilter = sampler.magFilter = index ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            sampler.mipmapMode = index ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
            sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sampler.maxLod = VK_LOD_CLAMP_NONE;
            if (backend->vkCreateSampler(host.device, &sampler, nullptr, &backend->samplers[index]) != VK_SUCCESS) return nullptr;
        }
        return backend.release();
    } catch (const std::bad_alloc &) {
        return nullptr;
    }
}

void garnet_fsr3_backend_destroy(garnet_fsr3_backend *backend) { delete backend; }

FfxApiResource garnet_fsr3_import(const garnet_fx_image_t &image, bool writable) {
    if (!image.image) return {};
    FfxApiSurfaceFormat format = FFX_API_SURFACE_FORMAT_UNKNOWN;
    for (const auto &entry : formats) if (entry.vk == image.format) format = entry.ffx;
    if (image.format == VK_FORMAT_D32_SFLOAT) format = FFX_API_SURFACE_FORMAT_R32_FLOAT;
    if (image.format == VK_FORMAT_D16_UNORM) format = FFX_API_SURFACE_FORMAT_R16_UNORM;
    FfxApiResource resource{};
    resource.resource = const_cast<garnet_fx_image_t *>(&image);
    resource.description = {FFX_API_RESOURCE_TYPE_TEXTURE2D, static_cast<uint32_t>(format), {image.extent.width}, {image.extent.height},
        {1}, 1, FFX_API_RESOURCE_FLAGS_NONE, writable ? FFX_API_RESOURCE_USAGE_UAV : FFX_API_RESOURCE_USAGE_READ_ONLY};
    resource.state = writable ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ;
    return resource;
}

VkResult garnet_fsr3_create_shared(garnet_fsr3_backend *backend, const FfxCreateResourceDescription &desc, FfxApiResource &out) {
    FfxResourceInternal resource;
    const VkResult result = backend->create(desc, resource);
    if (result == VK_SUCCESS) out = backend->exported(resource);
    return result;
}

void garnet_fsr3_begin_encode(garnet_fsr3_backend *backend, const garnet_fsr3_encode_info &encode) {
    backend->jobs.reset();
    backend->encode = encode;
}

VkResult garnet_fsr3_finish_encode(garnet_fsr3_backend *backend, FfxErrorCode sdk_result) {
    backend->encode = {};
    for (auto &resource : backend->resources) if (resource && resource->borrowed) resource.reset();
    if (sdk_result != FFX_OK && backend->error == VK_SUCCESS) backend->error = VK_ERROR_INITIALIZATION_FAILED;
    return backend->error;
}

namespace {
garnet_fsr3_backend &backend_for(FfxInterface *interface) {
    return *static_cast<garnet_fsr3_backend *>(interface->device);
}
}  // namespace

FfxInterface garnet_fsr3_backend_interface(garnet_fsr3_backend *backend) {
    FfxInterface interface{};
    interface.device = backend;
    backend->jobs.attach(interface);
    interface.fpCreateBackendContext = [](FfxInterface *, FfxEffect, FfxEffectBindlessConfig *, FfxUInt32 *context) -> FfxErrorCode {
        *context = 0;
        return FFX_OK;
    };
    interface.fpDestroyBackendContext = [](FfxInterface *, FfxUInt32) -> FfxErrorCode { return FFX_OK; };
    interface.fpGetDeviceCapabilities = [](FfxInterface *interface, FfxDeviceCapabilities *caps) -> FfxErrorCode {
        *caps = {};
        caps->maximumSupportedShaderModel = FFX_SHADER_MODEL_6_2;
        caps->waveLaneCountMin = caps->waveLaneCountMax = backend_for(interface).optical_search_wave;
        return FFX_OK;
    };
    interface.fpCreateResource = [](FfxInterface *interface, const FfxCreateResourceDescription *desc, FfxUInt32, FfxResourceInternal *out) {
        auto &backend = backend_for(interface);
        return backend.report(backend.create(*desc, *out));
    };
    interface.fpDestroyResource = [](FfxInterface *interface, FfxResourceInternal handle, FfxUInt32) -> FfxErrorCode {
        auto &backend = backend_for(interface);
        if (auto *resource = backend.find(handle)) {
            backend.release(*resource);
            backend.resources[handle.internalIndex].reset();
        }
        return FFX_OK;
    };
    interface.fpRegisterResource = [](FfxInterface *interface, const FfxApiResource *external, FfxUInt32, FfxResourceInternal *out) -> FfxErrorCode {
        *out = {};
        if (!external->resource) return FFX_OK;
        auto &backend = backend_for(interface);
        for (size_t index = 1; index < backend.resources.size(); ++index) {
            const auto &resource = backend.resources[index];
            if (resource && &resource->image == external->resource) {
                out->internalIndex = static_cast<int32_t>(index);
                return FFX_OK;
            }
        }
        const size_t slot = backend.free_slot();
        if (slot == backend.resources.size()) return backend.report(VK_ERROR_TOO_MANY_OBJECTS);
        auto resource = std::unique_ptr<fsr_resource>(new (std::nothrow) fsr_resource);
        if (!resource) return backend.report(VK_ERROR_OUT_OF_HOST_MEMORY);
        resource->description = external->description;
        resource->image = *static_cast<const garnet_fx_image_t *>(external->resource);
        resource->borrowed = true;
        backend.resources[slot] = std::move(resource);
        out->internalIndex = static_cast<int32_t>(slot);
        return FFX_OK;
    };
    interface.fpUnregisterResources = [](FfxInterface *interface, FfxCommandList, FfxUInt32) -> FfxErrorCode {
        for (auto &resource : backend_for(interface).resources) if (resource && resource->borrowed) resource.reset();
        return FFX_OK;
    };
    interface.fpGetResource = [](FfxInterface *interface, FfxResourceInternal handle) { return backend_for(interface).exported(handle); };
    interface.fpGetResourceDescription = [](FfxInterface *interface, FfxResourceInternal handle) {
        const auto *resource = backend_for(interface).find(handle);
        return resource ? resource->description : FfxApiResourceDescription{};
    };
    interface.fpCreatePipeline = [](FfxInterface *interface, FfxShaderBlob *blob,
                                    const FfxPipelineDescription *desc, FfxUInt32, FfxPipelineState *out) -> FfxErrorCode {
        auto &backend = backend_for(interface);
        if (!blob || !blob->entryName || std::strcmp(blob->entryName, "GARNET_FSR3_SHADER_KEY") != 0)
            return backend.report(VK_ERROR_INITIALIZATION_FAILED);
        const auto effect = static_cast<FfxEffect>(blob->size);
        const FfxPass pass = blob->cbvCount;
        const uint32_t permutation = blob->srvTextureCount;
        garnet_fsr3_pipeline_variant variant;
        if (!garnet_fsr3_pipeline_select(effect, pass, permutation, backend.optical_search_wave, variant))
            return backend.report(VK_ERROR_FEATURE_NOT_PRESENT);
        for (auto &entry : backend.kernels) {
            if (entry.handle) continue;
            size_t bytes = GARNET_FSR3_MAX_MODULE_BYTES;
            std::unique_ptr<uint32_t[]> code(new (std::nothrow) uint32_t[bytes / sizeof(uint32_t)]);
            if (!code) return backend.report(VK_ERROR_OUT_OF_HOST_MEMORY);
            VkResult result;
            try {
                result = backend.shaders.load_verified(backend.shaders.context, variant.shader.path, code.get(), &bytes);
            } catch (const std::bad_alloc &) {
                return backend.report(VK_ERROR_OUT_OF_HOST_MEMORY);
            }
            if (result == VK_SUCCESS) result = garnet_fsr3_pipeline_create(backend.host, variant, code.get(), bytes, *desc, *out);
            if (result == VK_SUCCESS) {
                entry = {static_cast<garnet_fsr3_kernel *>(out->pipeline), variant.shader};
            }
            return backend.report(result);
        }
        return backend.report(VK_ERROR_TOO_MANY_OBJECTS);
    };
    interface.fpDestroyPipeline = [](FfxInterface *interface, FfxPipelineState *pipeline, FfxUInt32) -> FfxErrorCode {
        for (auto &entry : backend_for(interface).kernels) {
            if (!entry.handle || entry.handle != pipeline->pipeline) continue;
            garnet_fsr3_kernel_destroy(entry.handle);
            pipeline->pipeline = nullptr;
            entry = {};
            break;
        }
        return FFX_OK;
    };
    interface.fpExecuteGpuJobs = [](FfxInterface *interface, FfxCommandList command, FfxUInt32) -> FfxErrorCode {
        auto &backend = backend_for(interface);
        if (!command || backend.encode.command != command || !backend.encode.allocate_set || !backend.encode.upload)
            return backend.report(VK_ERROR_INITIALIZATION_FAILED);
        if (backend.error != VK_SUCCESS) return FFX_ERROR_BACKEND_API_ERROR;
        backend.barrier();
        return backend.report(backend.jobs.record([&](const FfxGpuJobDescription &job) {
            const auto result = backend.run(job);
            if (result != VK_SUCCESS) std::fprintf(stderr, "FidelityFX job %ls failed: %d\n", job.jobLabel, result);
            return result;
        }));
    };
    return interface;
}
