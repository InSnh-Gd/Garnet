#include <vulkan/vulkan.h>

#include "garnet_fsr3_dispatch.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); exit(1); } } while (0)
#define VK_CHECK(expr) do { VkResult status = (expr); if (status != VK_SUCCESS) { fprintf(stderr, "%d: %s = %d\n", __LINE__, #expr, status); exit(1); } } while (0)

typedef struct {
    VkDevice device;
    VkDescriptorPool pool;
    VkPhysicalDeviceMemoryProperties memory;
} TestDevice;

static VKAPI_ATTR void VKAPI_CALL without_float_storage(VkPhysicalDevice physical, VkFormat format,
                                                       VkFormatProperties *properties) {
    vkGetPhysicalDeviceFormatProperties(physical, format, properties);
    if (format == VK_FORMAT_R32_SFLOAT) properties->optimalTilingFeatures &= ~VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instance_proc_without_float_storage(VkInstance instance, const char *name) {
    if (strcmp(name, "vkGetPhysicalDeviceFormatProperties") == 0) return (PFN_vkVoidFunction)without_float_storage;
    return vkGetInstanceProcAddr(instance, name);
}

static VkDeviceMemory allocate(const TestDevice *test, VkMemoryRequirements requirements, VkMemoryPropertyFlags flags) {
    for (uint32_t index = 0; index < test->memory.memoryTypeCount; ++index) {
        if (!(requirements.memoryTypeBits & (1u << index)) || (test->memory.memoryTypes[index].propertyFlags & flags) != flags) continue;
        VkDeviceMemory memory;
        VK_CHECK(vkAllocateMemory(test->device, &(VkMemoryAllocateInfo){
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size, .memoryTypeIndex = index,
        }, NULL, &memory));
        return memory;
    }
    CHECK(!"no compatible memory type");
    return VK_NULL_HANDLE;
}

static VkDescriptorSet allocate_set(void *context, VkDescriptorSetLayout layout) {
    TestDevice *test = context;
    VkDescriptorSet set;
    VK_CHECK(vkAllocateDescriptorSets(test->device, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = test->pool, .descriptorSetCount = 1, .pSetLayouts = &layout,
    }, &set));
    return set;
}

static void transition(VkCommandBuffer command, const garnet_fx_image_t *image,
                       VkImageLayout old, VkImageLayout next, VkPipelineStageFlags source, VkAccessFlags source_access,
                       VkPipelineStageFlags destination, VkAccessFlags destination_access) {
    vkCmdPipelineBarrier(command, source, destination, 0, 0, NULL, 0, NULL, 1, &(VkImageMemoryBarrier){
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .image = image->image,
        .oldLayout = old, .newLayout = next, .srcAccessMask = source_access, .dstAccessMask = destination_access,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    });
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    FILE *file = fopen(argv[1], "rb");
    CHECK(file && !fseek(file, 0, SEEK_END));
    long length = ftell(file);
    CHECK(length > 0 && !fseek(file, 0, SEEK_SET));
    uint32_t *code = malloc((size_t)length);
    CHECK(code && fread(code, 1, (size_t)length, file) == (size_t)length && !fclose(file));

    garnet_fx_vk_host_t host = {.get_instance_proc_addr = vkGetInstanceProcAddr, .get_device_proc_addr = vkGetDeviceProcAddr};
    uint32_t api, count = 1;
    VK_CHECK(vkEnumerateInstanceVersion(&api));
    CHECK(api >= VK_API_VERSION_1_4);
    VK_CHECK(vkCreateInstance(&(VkInstanceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &(VkApplicationInfo){
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_4,
        },
    }, NULL, &host.instance));
    VK_CHECK(vkEnumeratePhysicalDevices(host.instance, &count, &host.physical_device));
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(host.physical_device, &properties);
    CHECK(properties.apiVersion >= VK_API_VERSION_1_4);
    printf("Vulkan 1.4 FSR dispatch: %s\n", properties.deviceName);
    vkGetPhysicalDeviceQueueFamilyProperties(host.physical_device, &count, NULL);
    VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
    CHECK(families);
    vkGetPhysicalDeviceQueueFamilyProperties(host.physical_device, &count, families);
    while (host.queue_family < count && !(families[host.queue_family].queueFlags & VK_QUEUE_COMPUTE_BIT)) ++host.queue_family;
    CHECK(host.queue_family < count);
    free(families);
    const float priority = 1.f;
    VK_CHECK(vkCreateDevice(host.physical_device, &(VkDeviceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = host.queue_family, .queueCount = 1, .pQueuePriorities = &priority,
        },
    }, NULL, &host.device));
    vkGetDeviceQueue(host.device, host.queue_family, 0, &host.queue);
    TestDevice test = {.device = host.device};
    vkGetPhysicalDeviceMemoryProperties(host.physical_device, &test.memory);
    garnet_fsr3_kernel *kernel;
    garnet_fx_vk_host_t missing_format = host;
    missing_format.get_instance_proc_addr = instance_proc_without_float_storage;
    CHECK(garnet_fsr3_kernel_create(&missing_format, code, (size_t)length, 0, false, &kernel) == VK_ERROR_FORMAT_NOT_SUPPORTED);
    CHECK(!kernel);
    VK_CHECK(garnet_fsr3_kernel_create(&host, code, (size_t)length, 0, false, &kernel));
    free(code);

    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2}};
    VK_CHECK(vkCreateDescriptorPool(host.device, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 2, .poolSizeCount = 3, .pPoolSizes = sizes,
    }, NULL, &test.pool));
    VkCommandPool commands;
    VK_CHECK(vkCreateCommandPool(host.device, &(VkCommandPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = host.queue_family,
    }, NULL, &commands));
    VkCommandBuffer command;
    VK_CHECK(vkAllocateCommandBuffers(host.device, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = commands, .commandBufferCount = 1,
    }, &command));
    VK_CHECK(vkBeginCommandBuffer(command, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}));

    enum { width = 8, pixels = width * width, readback_bytes = pixels * sizeof(float) };
    garnet_fx_image_t images[3];
    VkDeviceMemory image_memory[3];
    VkMemoryRequirements requirements;
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    for (uint32_t index = 0; index < 3; ++index) {
        bool output = index == 2;
        images[index] = (garnet_fx_image_t){.extent = {width, width},
            .format = output ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT,
            .layout = output ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VK_CHECK(vkCreateImage(host.device, &(VkImageCreateInfo){
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = images[index].format,
            .extent = {width, width, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
            .usage = output ? VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT : VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        }, NULL, &images[index].image));
        vkGetImageMemoryRequirements(host.device, images[index].image, &requirements);
        image_memory[index] = allocate(&test, requirements, 0);
        VK_CHECK(vkBindImageMemory(host.device, images[index].image, image_memory[index], 0));
        VK_CHECK(vkCreateImageView(host.device, &(VkImageViewCreateInfo){
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = images[index].image, .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = images[index].format, .subresourceRange = range,
        }, NULL, &images[index].view));
        if (output) {
            transition(command, &images[index], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            continue;
        }
        transition(command, &images[index], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        const VkClearColorValue color = {.float32 = {index ? .25f : 0.f, 0.f, 0.f, 1.f}};
        vkCmdClearColorImage(command, images[index].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
        transition(command, &images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, images[index].layout,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }

    VkDeviceSize alignment = properties.limits.minUniformBufferOffsetAlignment;
    VkDeviceSize constants_offset = (2 * readback_bytes + alignment - 1) & ~(alignment - 1);
    VkDeviceSize stride = alignment > 16 ? alignment : 16;
    VkBuffer buffer;
    VK_CHECK(vkCreateBuffer(host.device, &(VkBufferCreateInfo){
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = constants_offset + 2 * stride,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    }, NULL, &buffer));
    vkGetBufferMemoryRequirements(host.device, buffer, &requirements);
    VkDeviceMemory buffer_memory = allocate(&test, requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_CHECK(vkBindBufferMemory(host.device, buffer, buffer_memory, 0));
    void *mapped;
    VK_CHECK(vkMapMemory(host.device, buffer_memory, 0, VK_WHOLE_SIZE, 0, &mapped));

    const garnet_fsr3_shader_layout *layout = garnet_fsr3_kernel_layout(kernel);
    CHECK(layout->binding_count == 4);
    garnet_fsr3_argument arguments[4] = {0};
    uint32_t output_arg = 4, constant_arg = 4;
    for (uint32_t index = 0; index < 4; ++index) {
        const garnet_fsr3_binding *binding = &layout->bindings[index];
        arguments[index].type = binding->type;
        if (binding->slot == 129) constant_arg = index;
        else if (binding->slot == 64) { arguments[index].image = images[2]; output_arg = index; }
        else { CHECK(binding->slot < 2); arguments[index].image = images[binding->slot]; }
    }
    CHECK(output_arg < 4 && constant_arg < 4);
    const uint32_t groups[3] = {1, 1, 1};
    arguments[constant_arg].buffer = (VkDescriptorBufferInfo){buffer, constants_offset, 16};
    arguments[output_arg].image.format = VK_FORMAT_R32_UINT;
    CHECK(garnet_fsr3_record(kernel, command, arguments, 4, groups, allocate_set, &test) == VK_ERROR_FORMAT_NOT_SUPPORTED);
    arguments[output_arg].image = images[2];
    arguments[constant_arg].buffer.range = 4;
    CHECK(garnet_fsr3_record(kernel, command, arguments, 4, groups, allocate_set, &test) != VK_SUCCESS);
    for (uint32_t pass = 0; pass < 2; ++pass) {
        VkDeviceSize offset = constants_offset + pass * stride;
        const float constants[4] = {pass ? 1.f : 2.f, 0.f, 0.f, 0.f};
        memcpy((char *)mapped + offset, constants, sizeof constants);
        arguments[constant_arg].buffer = (VkDescriptorBufferInfo){buffer, offset, sizeof constants};
        VK_CHECK(garnet_fsr3_record(kernel, command, arguments, 4, groups, allocate_set, &test));
        transition(command, &images[2], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        vkCmdCopyImageToBuffer(command, images[2].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &(VkBufferImageCopy){
            .bufferOffset = pass * readback_bytes, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {width, width, 1},
        });
        transition(command, &images[2], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    }
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &(VkMemoryBarrier){
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    }, 0, NULL, 0, NULL);
    VK_CHECK(vkEndCommandBuffer(command));
    VK_CHECK(vkQueueSubmit(host.queue, 1, &(VkSubmitInfo){
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &command,
    }, VK_NULL_HANDLE));
    VK_CHECK(vkQueueWaitIdle(host.queue));
    for (uint32_t index = 0; index < 2 * pixels; ++index)
        CHECK(fabsf(((const float *)mapped)[index] - (index < pixels ? .5f : .25f)) < 1e-6f);
    puts("HLSL reactive dispatch: 128/128 pixels, distinct constants, typed output and short uniform rejection");

    vkDestroyCommandPool(host.device, commands, NULL);
    vkDestroyDescriptorPool(host.device, test.pool, NULL);
    garnet_fsr3_kernel_destroy(kernel);
    for (uint32_t index = 0; index < 3; ++index) {
        vkDestroyImageView(host.device, images[index].view, NULL);
        vkDestroyImage(host.device, images[index].image, NULL);
        vkFreeMemory(host.device, image_memory[index], NULL);
    }
    vkUnmapMemory(host.device, buffer_memory);
    vkDestroyBuffer(host.device, buffer, NULL);
    vkFreeMemory(host.device, buffer_memory, NULL);
    vkDestroyDevice(host.device, NULL);
    vkDestroyInstance(host.instance, NULL);
    return 0;
}
