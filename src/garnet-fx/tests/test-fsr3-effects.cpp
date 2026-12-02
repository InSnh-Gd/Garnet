#include "garnet_fsr3_effect.h"
#include "garnet_fx_pacing.h"

#include <upscalers/fsr3/include/ffx_fsr3upscaler.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#define REQUIRE(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); std::exit(1); \
} } while (0)
#define CHECK(call) do { const auto result = (call); if (result != 0) { \
    std::fprintf(stderr, "line %d: %s returned %#x\n", __LINE__, #call, unsigned(result)); std::exit(1); \
} } while (0)

namespace {

constexpr uint32_t frame_count = 8, reset_frame = 4;
constexpr VkImageSubresourceRange color_range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

struct Vulkan {
    VkInstance instance{};
    VkDebugUtilsMessengerEXT messenger{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    uint32_t family{};
    uint32_t wave{};
    VkPhysicalDeviceProperties properties{};
    VkPhysicalDeviceMemoryProperties memory{};

    explicit Vulkan(bool framegen) {
        uint32_t instance_version;
        CHECK(vkEnumerateInstanceVersion(&instance_version));
        REQUIRE(VK_API_VERSION_VARIANT(instance_version) == 0 && instance_version >= VK_API_VERSION_1_4);
        const VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "Garnet FSR", 0, nullptr, 0, VK_API_VERSION_1_4};
        const char *debug_utils = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        const VkDebugUtilsMessengerCreateInfoEXT debug{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, nullptr, 0,
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT, VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT,
            [](VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT,
               const VkDebugUtilsMessengerCallbackDataEXT *message, void *) -> VkBool32 {
                std::fprintf(stderr, "%s\n", message->pMessage);
                std::_Exit(1);
            }, nullptr};
        const VkInstanceCreateInfo instance_info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &debug, 0, &application, 0, nullptr, 1, &debug_utils};
        CHECK(vkCreateInstance(&instance_info, nullptr, &instance));
        const auto create_messenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
        CHECK(create_messenger(instance, &debug, nullptr, &messenger));
        uint32_t count = 1;
        CHECK(vkEnumeratePhysicalDevices(instance, &count, &physical));
        REQUIRE(count == 1);
        VkPhysicalDeviceVulkan13Properties subgroup{};
        subgroup.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
        VkPhysicalDeviceProperties2 queried{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &subgroup, {}};
        vkGetPhysicalDeviceProperties2(physical, &queried);
        properties = queried.properties;
        REQUIRE(VK_API_VERSION_VARIANT(properties.apiVersion) == 0 && properties.apiVersion >= VK_API_VERSION_1_4);
        const auto print_version = [](const char *label, uint32_t version) {
            std::printf("%s Vulkan %u.%u.%u\n", label, VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version), VK_API_VERSION_PATCH(version));
        };
        print_version("Instance", instance_version);
        print_version("Physical device", properties.apiVersion);
        std::printf("Device: %s\n", properties.deviceName);

        VkPhysicalDeviceSubgroupSizeControlFeatures size_control{};
        size_control.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES;
        VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR derivatives{};
        derivatives.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR;
        derivatives.pNext = framegen ? &size_control : nullptr;
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &derivatives, {}};
        vkGetPhysicalDeviceFeatures2(physical, &features);
        REQUIRE(derivatives.computeDerivativeGroupLinear && features.features.shaderStorageImageExtendedFormats);
        derivatives.computeDerivativeGroupQuads = VK_FALSE;
        features.features = {};
        features.features.shaderStorageImageExtendedFormats = VK_TRUE;
        if (framegen) {
            REQUIRE(size_control.subgroupSizeControl && size_control.computeFullSubgroups);
            REQUIRE(subgroup.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT);
            for (const uint32_t candidate : {32u, 64u}) {
                if (subgroup.minSubgroupSize <= candidate && candidate <= subgroup.maxSubgroupSize) {
                    wave = candidate;
                    break;
                }
            }
            REQUIRE(wave);
            std::printf("Optical flow search subgroup size: %u\n", wave);
        }
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        while (family < count && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) ++family;
        REQUIRE(family < count);
        const float priority = 1.0f;
        const VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, &priority};
        const char *extension = VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME;
        const VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features, 0, 1, &queue_info, 0, nullptr, 1, &extension, nullptr};
        CHECK(vkCreateDevice(physical, &device_info, nullptr, &device));
        vkGetDeviceQueue(device, family, 0, &queue);
        vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    }

    ~Vulkan() {
        vkDestroyDevice(device, nullptr);
        const auto destroy_messenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
        destroy_messenger(instance, messenger, nullptr);
        vkDestroyInstance(instance, nullptr);
    }

    VkDeviceMemory allocate(VkMemoryRequirements requirements, VkMemoryPropertyFlags flags) const {
        uint32_t index = 0;
        while (index < memory.memoryTypeCount && (!(requirements.memoryTypeBits & (1u << index)) ||
               (memory.memoryTypes[index].propertyFlags & flags) != flags)) ++index;
        REQUIRE(index < memory.memoryTypeCount);
        const VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, requirements.size, index};
        VkDeviceMemory out;
        CHECK(vkAllocateMemory(device, &info, nullptr, &out));
        return out;
    }
};

struct Image {
    VkDevice device;
    VkDeviceMemory memory{};
    garnet_fx_image_t image{};

    Image(const Vulkan &vk, VkFormat format, VkExtent2D size, bool writable) : device(vk.device) {
        image.format = format;
        image.extent = size;
        VkImageCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {size.width, size.height, 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | (writable ? VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                                                          : VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        CHECK(vkCreateImage(device, &info, nullptr, &image.image));
        VkMemoryRequirements requirements;
        vkGetImageMemoryRequirements(device, image.image, &requirements);
        memory = vk.allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        CHECK(vkBindImageMemory(device, image.image, memory, 0));
        const VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, image.image,
            VK_IMAGE_VIEW_TYPE_2D, format, {}, color_range};
        CHECK(vkCreateImageView(device, &view, nullptr, &image.view));
    }

    ~Image() {
        vkDestroyImageView(device, image.view, nullptr);
        vkDestroyImage(device, image.image, nullptr);
        vkFreeMemory(device, memory, nullptr);
    }

    void transition(VkCommandBuffer command, VkImageLayout layout) {
        const VkAccessFlags source = image.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        const VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, source,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, image.layout, layout,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image.image, color_range};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            0, 0, nullptr, 0, nullptr, 1, &barrier);
        image.layout = layout;
    }

    VkBufferImageCopy region(VkDeviceSize offset) const {
        return {offset, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {image.extent.width, image.extent.height, 1}};
    }

    void clear(VkCommandBuffer command, VkClearColorValue value) {
        transition(command, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(command, image.image, image.layout, &value, 1, &color_range);
        transition(command, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }

    void upload(VkCommandBuffer command, VkBuffer buffer, VkDeviceSize offset) {
        transition(command, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const auto copy = region(offset);
        vkCmdCopyBufferToImage(command, buffer, image.image, image.layout, 1, &copy);
        transition(command, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
};

struct Recording {
    VkDevice device;
    VkDescriptorPool descriptors{};
    VkBuffer transfer{};
    uint8_t *mapped{};
    VkDeviceSize offset{}, end{}, alignment{};
    unsigned dispatches{};
};

VkDescriptorSet allocate_set(void *context, VkDescriptorSetLayout layout) {
    auto &record = *static_cast<Recording *>(context);
    const VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, record.descriptors, 1, &layout};
    VkDescriptorSet set;
    CHECK(vkAllocateDescriptorSets(record.device, &info, &set));
    ++record.dispatches;
    return set;
}

VkResult upload(void *context, const void *data, size_t size, VkDescriptorBufferInfo *out) {
    auto &record = *static_cast<Recording *>(context);
    record.offset = (record.offset + record.alignment - 1) & ~(record.alignment - 1);
    if (record.offset >= record.end || size > record.end - record.offset) return VK_ERROR_OUT_OF_HOST_MEMORY;
    std::memcpy(record.mapped + record.offset, data, size);
    *out = {record.transfer, record.offset, size};
    record.offset += size;
    return VK_SUCCESS;
}

struct Shaders {
    std::string directory;
    std::set<std::string> executed;
};

VkResult load_module(void *context, const char *path, void *data, size_t *size) {
    auto &shaders = *static_cast<Shaders *>(context);
    std::ifstream file(shaders.directory + "/" + path, std::ios::binary | std::ios::ate);
    const auto length = file.tellg();
    if (length <= 0 || static_cast<uint64_t>(length) > *size || length % 4) return VK_ERROR_INITIALIZATION_FAILED;
    file.seekg(0);
    *size = static_cast<size_t>(length);
    return file.read(static_cast<char *>(data), length) ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
}

int phase(uint32_t frame) {
    return -2 * static_cast<int>(frame) + (frame % 2 ? 4 : 0);
}

float scene(int column, uint32_t row, uint32_t width) {
    uint32_t seed = row * width + (static_cast<uint32_t>(column + 2 * width) % width);
    seed = (seed ^ (seed >> 16)) * 0x45d9f3bu;
    seed = (seed ^ (seed >> 16)) * 0x45d9f3bu;
    return static_cast<float>((seed ^ (seed >> 16)) & 255) / 255.0f;
}

float moving_scene(float x, float y, uint32_t frame) {
    return 0.5f + 0.24f * std::sin(1.6f * (x - frame)) * std::sin(1.4f * (y - 0.5f * frame));
}

}  // namespace

int main(int argc, char **argv) {
    REQUIRE(argc == 3);
    const bool composited = std::strcmp(argv[2], "framegen-composited") == 0;
    const bool framegen = composited || std::strcmp(argv[2], "framegen") == 0;
    const bool require_quality = std::strcmp(argv[2], "upscale-moving-quality") == 0;
    const bool inverted_jitter = std::strcmp(argv[2], "upscale-inverted-jitter") == 0;
    const bool inverted_motion = std::strcmp(argv[2], "upscale-inverted-motion") == 0;
    const bool negative = inverted_jitter || inverted_motion;
    const bool moving = require_quality || negative || std::strcmp(argv[2], "upscale-moving") == 0;
    REQUIRE(framegen || moving || std::strcmp(argv[2], "upscale") == 0);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Vulkan vk(framegen);
    Shaders shaders{argv[1], {}};
    garnet_fx_vk_host_t host{};
    host.instance = vk.instance;
    host.physical_device = vk.physical;
    host.device = vk.device;
    host.get_instance_proc_addr = vkGetInstanceProcAddr;
    host.get_device_proc_addr = vkGetDeviceProcAddr;
    const garnet_fsr3_shader_source source{&shaders, load_module, [](void *context, const char *path) {
        static_cast<Shaders *>(context)->executed.emplace(path);
    }};
    const VkExtent2D input = framegen ? VkExtent2D{256, 256} : VkExtent2D{128, 128};
    const VkExtent2D output = framegen ? input : VkExtent2D{192, 192};
    const garnet_fsr3_effect_config config{input, output, false, false, false};
    const auto destroy_upscale = garnet_fsr3_upscaler_destroy;
    const auto destroy_framegen = garnet_fsr3_framegen_destroy;
    std::unique_ptr<garnet_fsr3_upscaler, decltype(destroy_upscale)> upscaler(
        framegen ? nullptr : garnet_fsr3_upscaler_create(&host, &source, &config), destroy_upscale);
    std::unique_ptr<garnet_fsr3_framegen, decltype(destroy_framegen)> interpolator(
        framegen ? garnet_fsr3_framegen_create(&host, &source, &config, vk.wave, VK_FORMAT_R16G16B16A16_SFLOAT) : nullptr,
        destroy_framegen);
    REQUIRE(upscaler || interpolator);

    Image color(vk, framegen ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM, framegen ? output : input, false);
    Image previous(vk, VK_FORMAT_R16G16B16A16_SFLOAT, output, false);
    Image depth(vk, VK_FORMAT_R32_SFLOAT, input, false);
    Image motion(vk, VK_FORMAT_R16G16_SFLOAT, input, false);
    Image overlay(vk, composited ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM, output, false);
    Image result(vk, VK_FORMAT_R16G16B16A16_SFLOAT, output, true);
    const VkDeviceSize output_bytes = output.width * output.height * 8;
    const VkDeviceSize overlay_offset = output_bytes * (1 + 2 * frame_count);
    const VkDeviceSize input_bytes = input.width * input.height * 4;
    const VkDeviceSize upload_start = framegen ? overlay_offset + (composited ? output_bytes : output_bytes / 2) :
        output_bytes + (moving ? input_bytes : 0);
    Recording record{vk.device};
    record.end = upload_start + 1024 * 1024;
    record.alignment = std::max<VkDeviceSize>(4, vk.properties.limits.minUniformBufferOffsetAlignment);
    const VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, record.end,
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
        VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    CHECK(vkCreateBuffer(vk.device, &buffer_info, nullptr, &record.transfer));
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(vk.device, record.transfer, &requirements);
    auto memory = vk.allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK(vkBindBufferMemory(vk.device, record.transfer, memory, 0));
    void *mapping;
    CHECK(vkMapMemory(vk.device, memory, 0, VK_WHOLE_SIZE, 0, &mapping));
    record.mapped = static_cast<uint8_t *>(mapping);
    if (framegen && !composited) {
        for (uint32_t row = 0; row < output.height; ++row) {
            auto *pixels = record.mapped + overlay_offset + row * output.width * 4;
            for (uint32_t column = 0; column < output.width; ++column) {
                *pixels++ = 255;
                *pixels++ = 64;
                *pixels++ = 0;
                *pixels++ = column < output.width / 2 ? 255 : 0;
            }
        }
    }
    if (framegen) {
        for (uint32_t frame = 0; frame < frame_count * 2; ++frame) {
            auto *pixels = reinterpret_cast<_Float16 *>(record.mapped + (1 + frame) * output_bytes);
            for (uint32_t row = 0; row < output.height; ++row) {
                for (uint32_t column = 0; column < output.width; ++column) {
                    const int position = static_cast<int>(column) + phase(frame % frame_count) + (frame >= frame_count ? 2 : 0);
                    const auto value = static_cast<_Float16>(scene(position, row, output.width));
                    *pixels++ = value;
                    *pixels++ = value;
                    *pixels++ = value;
                    *pixels++ = 1;
                    if (composited && frame == frame_count - 1) {
                        auto *present = reinterpret_cast<_Float16 *>(record.mapped + overlay_offset) +
                            4 * (row * output.width + column);
                        const bool has_ui = column < output.width / 2;
                        present[0] = has_ui ? 1 : value;
                        present[1] = has_ui ? 0.25f : value;
                        present[2] = has_ui ? 0 : value;
                        present[3] = 1;
                    }
                }
            }
        }
    }

    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2048}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 512}};
    const VkDescriptorPoolCreateInfo descriptor_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 256, 5, sizes};
    CHECK(vkCreateDescriptorPool(vk.device, &descriptor_info, nullptr, &record.descriptors));
    const VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, vk.family};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(vk.device, &pool_info, nullptr, &pool));
    const VkCommandBufferAllocateInfo command_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer command;
    CHECK(vkAllocateCommandBuffers(vk.device, &command_info, &command));
    const garnet_fsr3_encode_info encode{command, &record, allocate_set, upload};

    double first_error = 0, late_error = 0, late_bilinear = 0;
    const uint32_t frames = moving ? 16 : frame_count;
    const int jitter_phases = ffxFsr3UpscalerGetJitterPhaseCount(input.width, output.width);
    const uint64_t period = UINT64_C(1000000000) / 120;
    uint64_t last_real_present = 0;
    for (uint32_t frame = 0; frame < frames; ++frame) {
        CHECK(vkResetDescriptorPool(vk.device, record.descriptors, 0));
        record.offset = upload_start;
        record.dispatches = 0;
        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        CHECK(vkBeginCommandBuffer(command, &begin));
        const bool reset = frame == 0 || (!framegen && !moving && frame == reset_frame);
        const bool compose = framegen && frame == frame_count - 1;
        const float expected = frame < reset_frame ? 0.25f : 0.75f;
        garnet_fsr3_coords jitter{};
        if (!framegen) CHECK(ffxFsr3UpscalerGetJitterOffset(&jitter.x, &jitter.y, frame, jitter_phases));
        if (framegen) {
            color.upload(command, record.transfer, (1 + frame) * output_bytes);
            previous.upload(command, record.transfer, (1 + frame_count + frame) * output_bytes);
            if (compose) overlay.upload(command, record.transfer, overlay_offset);
        } else if (moving) {
            auto *pixels = record.mapped + output_bytes;
            for (uint32_t row = 0; row < input.height; ++row) {
                for (uint32_t column = 0; column < input.width; ++column) {
                    const auto value = static_cast<uint8_t>(std::lround(255 * moving_scene(column - jitter.x, row - jitter.y, frame)));
                    *pixels++ = value;
                    *pixels++ = value;
                    *pixels++ = value;
                    *pixels++ = 255;
                }
            }
            color.upload(command, record.transfer, output_bytes);
        } else if (reset) {
            color.clear(command, {{expected, expected, expected, 1}});
        }
        if (!frame) depth.clear(command, {{0.5f, 0, 0, 1}});
        const float motion_sign = inverted_motion ? 1.0f : -1.0f;
        motion.clear(command, {{moving ? motion_sign / input.width : framegen && frame ? -2.0f / input.width : 0.0f,
                               moving ? motion_sign * 0.5f / input.height : 0.0f, 0, 1}});
        result.transition(command, VK_IMAGE_LAYOUT_GENERAL);

        garnet_fsr3_frame frame_info{};
        frame_info.color = color.image;
        frame_info.depth = depth.image;
        frame_info.motion = motion.image;
        frame_info.output = result.image;
        frame_info.render_size = input;
        frame_info.motion_scale = {static_cast<float>(input.width), static_cast<float>(input.height)};
        frame_info.time_delta_ms = 16.667f;
        frame_info.near_plane = 0.1f;
        frame_info.far_plane = 100.0f;
        frame_info.vertical_fov = 1.0f;
        frame_info.reset = reset;
        frame_info.jitter = inverted_jitter ? garnet_fsr3_coords{-jitter.x, -jitter.y} : jitter;
        if (framegen) {
            frame_info.ui = compose ? overlay.image : garnet_fx_image_t{};
            frame_info.ui_already_composited = compose && composited;
            CHECK(garnet_fsr3_framegen_encode(interpolator.get(), &encode, &frame_info, &previous.image));
        } else {
            const garnet_fx_image_t optional{};
            CHECK(garnet_fsr3_upscaler_encode(upscaler.get(), &encode, &frame_info, &optional, &optional, 1.0f));
        }
        REQUIRE(record.dispatches >= (framegen ? 29u : 7u));
        result.transition(command, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        const auto readback = result.region(0);
        vkCmdCopyImageToBuffer(command, result.image.image, result.image.layout, record.transfer, 1, &readback);
        const VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &read, 0, nullptr, 0, nullptr);
        CHECK(vkEndCommandBuffer(command));
        const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &command, 0, nullptr};
        CHECK(vkQueueSubmit(vk.queue, 1, &submit, VK_NULL_HANDLE));
        CHECK(vkQueueWaitIdle(vk.queue));
        if (framegen) {
            const bool late = frame == 4;
            const uint64_t ready = last_real_present ? last_real_present + period + late : period;
            garnet_fx_presents presents{};
            REQUIRE(garnet_fx_schedule(last_real_present, ready, period, !reset, &presents));
            REQUIRE(presents.interpolated == (reset || late ? 0 : last_real_present + period));
            REQUIRE(presents.real == (reset ? period : last_real_present + 2 * period));
            last_real_present = presents.real;
            std::printf("Presentation targets frame=%u midpoint=%llu real=%llu ns\n", frame,
                static_cast<unsigned long long>(presents.interpolated), static_cast<unsigned long long>(presents.real));
        }

        const auto *pixels = reinterpret_cast<const _Float16 *>(record.mapped);
        unsigned matched = 0, samples = 0;
        double midpoint_error = 0, current_error = 0;
        double upscale_error = 0, bilinear_error = 0;
        for (uint32_t row = 8; row < output.height - 8; ++row) {
            for (uint32_t column = 8; column < output.width - 8; ++column) {
                const auto *pixel = pixels + 4 * (row * output.width + column);
                if (framegen) {
                    if (compose && column < output.width / 2) {
                        REQUIRE(static_cast<float>(pixel[0]) == 1.0f &&
                                std::abs(static_cast<float>(pixel[1]) - (composited ? 0.25f : 64.0f / 255.0f)) < 0.001f &&
                                static_cast<float>(pixel[2]) == 0.0f);
                        ++matched;
                        continue;
                    }
                    const int position = static_cast<int>(column) + phase(frame);
                    const float measured = static_cast<float>(*pixel);
                    REQUIRE(std::isfinite(measured));
                    midpoint_error += std::abs(measured - scene(position + (reset ? 0 : 1), row, output.width));
                    current_error += std::abs(measured - scene(position, row, output.width));
                } else if (moving) {
                    const float x = (column + 0.5f) * input.width / output.width - 0.5f;
                    const float y = (row + 0.5f) * input.height / output.height - 0.5f;
                    const float reference = moving_scene(x, y, frame);
                    const float aligned_x = x + jitter.x, aligned_y = y + jitter.y;
                    const auto left = static_cast<uint32_t>(aligned_x), top = static_cast<uint32_t>(aligned_y);
                    const float dx = aligned_x - left, dy = aligned_y - top;
                    const auto *samples_rgba = record.mapped + output_bytes + 4 * (top * input.width + left);
                    const auto *bottom = samples_rgba + 4 * input.width;
                    const float linear = ((1 - dy) * ((1 - dx) * samples_rgba[0] + dx * samples_rgba[4]) +
                        dy * ((1 - dx) * bottom[0] + dx * bottom[4])) / 255.0f;
                    const float actual = static_cast<float>(pixel[0]);
                    REQUIRE(std::isfinite(actual));
                    upscale_error += (actual - reference) * (actual - reference);
                    bilinear_error += (linear - reference) * (linear - reference);
                } else {
                    matched += std::abs(static_cast<float>(pixel[0]) - expected) < 0.006f &&
                               std::abs(static_cast<float>(pixel[1]) - expected) < 0.006f &&
                               std::abs(static_cast<float>(pixel[2]) - expected) < 0.006f;
                }
                ++samples;
            }
        }
        if (framegen) {
            std::printf("Frame %u, %u dispatches: midpoint MAE=%.6f, current MAE=%.6f\n",
                frame, record.dispatches, midpoint_error / samples, current_error / samples);
            REQUIRE(reset ? midpoint_error / samples < 0.006 : midpoint_error / samples < 0.03 && midpoint_error < 0.5 * current_error);
            if (compose) {
                REQUIRE(matched == (output.width / 2 - 8) * (output.height - 16));
                std::printf("%s UI: %u UI pixels matched and %u scene pixels preserved\n",
                    composited ? "Composited" : "Separate", matched, samples);
            }
        } else if (moving) {
            const double fsr_mse = upscale_error / samples, linear_mse = bilinear_error / samples;
            std::printf("Frame %u: FSR PSNR=%.3f dB, jitter-corrected bilinear PSNR=%.3f dB\n",
                frame, -10 * std::log10(fsr_mse), -10 * std::log10(linear_mse));
            if (!frame) first_error = fsr_mse;
            if (frame >= frames - 4) { late_error += fsr_mse; late_bilinear += linear_mse; }
        } else {
            std::printf("Frame %u, %u dispatches: %u/%u pixels match %.3f\n", frame, record.dispatches, matched, samples, expected);
            REQUIRE(matched == samples);
        }
    }
    if (moving && !negative) REQUIRE(late_error / 4 < first_error);
    if (require_quality) REQUIRE(late_error < late_bilinear);
    if (negative) REQUIRE(late_error > late_bilinear);
    REQUIRE(shaders.executed.size() >= (framegen ? 16u : 7u));
    for (const auto &path : shaders.executed) std::printf("Executed %s\n", path.c_str());
    vkDestroyCommandPool(vk.device, pool, nullptr);
    vkDestroyDescriptorPool(vk.device, record.descriptors, nullptr);
    vkUnmapMemory(vk.device, memory);
    vkDestroyBuffer(vk.device, record.transfer, nullptr);
    vkFreeMemory(vk.device, memory, nullptr);
}
