// Self-contained macOS Minecraft Vulkan prep harness for Garnet RADV.
// Covers both VulkanMod 1.21.x (GLFW) and official Minecraft 26.x RenderPearl (SDL3) profiles:
// dynamic libvulkan.1.dylib loading (rejecting MoltenVK fallback by default), VK_EXT_metal_surface
// + CAMetalLayer, extension/feature/limit/queue/format audit (VULKANMOD_READY + MC26_OFFICIAL_VULKAN_READY),
// VulkanMod direct swapchain dynamic rendering, MC 26.x offscreen GENERAL + VK_KHR_push_descriptor +
// VK_EXT_vertex_attribute_divisor + VK_KHR_synchronization2 + timelineSemaphore + VK_AMD_buffer_marker +
// GPU timestamp2 + Y-flipped vkCmdBlitImage into TRANSFER_DST swapchain, live resize, and pixel oracle.
//
// Build & run on macOS via:
//   VK_ICD_FILENAMES=/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/vulkan/radeon_icd.x86_64.json \
//     bash src/garnet-metal/tests/run-metal-test.sh --appkit --quartz --vk-inc /path/to/vulkan/include \
//       vulkan-minecraft-prep /tmp/vk-mc-prep -- --profile all

#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "vulkan_mc_audit.h"

#include <dlfcn.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ARC-safe mirror of VkMetalSurfaceCreateInfoEXT (avoids ObjC object pointer in C struct).
#define GARNET_VK_EXT_METAL_SURFACE_NAME "VK_EXT_metal_surface"
typedef struct GarnetMetalSurfaceCreateInfoEXT {
    VkStructureType sType;
    const void *pNext;
    VkFlags flags;
    const void *pLayer;
} GarnetMetalSurfaceCreateInfoEXT;

typedef VkResult (VKAPI_PTR *PFN_GarnetCreateMetalSurfaceEXT)(
    VkInstance instance,
    const GarnetMetalSurfaceCreateInfoEXT *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSurfaceKHR *pSurface);

// Verified SPIR-V 1.5 (Vulkan 1.2) shaders compiled from GLSL 450 and checked with spirv-val.
// Vertex inputs: loc0 vec3 inPos, loc1 float inShade (binding 0, per-vertex);
//                loc2 vec3 inInstOffset, loc3 vec3 inInstColor (binding 1, per-instance).
// UBO set=0 binding=0: mat4 projView; vec4 anim;
// Push constants (VERTEX, 32 B): vec4 tintScale; vec4 extraOffset;
static const uint32_t kVoxelVertSpv[558] = {
    0x07230203u, 0x00010500u, 0x0008000bu, 0x0000004bu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x000d000fu, 0x00000000u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000bu, 0x00000010u, 0x00000019u,
    0x00000026u, 0x0000002au, 0x00000038u, 0x00000039u, 0x0000003cu, 0x00030003u, 0x00000002u, 0x000001c2u,
    0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00050005u, 0x00000009u, 0x6c726f77u, 0x736f5064u,
    0x00000000u, 0x00040005u, 0x0000000bu, 0x6f506e69u, 0x00000073u, 0x00050005u, 0x0000000eu, 0x68737550u,
    0x61746144u, 0x00000000u, 0x00060006u, 0x0000000eu, 0x00000000u, 0x746e6974u, 0x6c616353u, 0x00000065u,
    0x00060006u, 0x0000000eu, 0x00000001u, 0x72747865u, 0x66664f61u, 0x00746573u, 0x00030005u, 0x00000010u,
    0x00006370u, 0x00060005u, 0x00000019u, 0x6e496e69u, 0x664f7473u, 0x74657366u, 0x00000000u, 0x00060005u,
    0x00000024u, 0x505f6c67u, 0x65567265u, 0x78657472u, 0x00000000u, 0x00060006u, 0x00000024u, 0x00000000u,
    0x505f6c67u, 0x7469736fu, 0x006e6f69u, 0x00070006u, 0x00000024u, 0x00000001u, 0x505f6c67u, 0x746e696fu,
    0x657a6953u, 0x00000000u, 0x00070006u, 0x00000024u, 0x00000002u, 0x435f6c67u, 0x4470696cu, 0x61747369u,
    0x0065636eu, 0x00070006u, 0x00000024u, 0x00000003u, 0x435f6c67u, 0x446c6c75u, 0x61747369u, 0x0065636eu,
    0x00030005u, 0x00000026u, 0x00000000u, 0x00050005u, 0x00000028u, 0x6d617246u, 0x4f425565u, 0x00000000u,
    0x00060006u, 0x00000028u, 0x00000000u, 0x6a6f7270u, 0x77656956u, 0x00000000u, 0x00050006u, 0x00000028u,
    0x00000001u, 0x6d696e61u, 0x00000000u, 0x00030005u, 0x0000002au, 0x006f6275u, 0x00050005u, 0x00000038u,
    0x4374756fu, 0x726f6c6fu, 0x00000000u, 0x00050005u, 0x00000039u, 0x6e496e69u, 0x6f437473u, 0x00726f6cu,
    0x00040005u, 0x0000003cu, 0x68536e69u, 0x00656461u, 0x00040047u, 0x0000000bu, 0x0000001eu, 0x00000000u,
    0x00030047u, 0x0000000eu, 0x00000002u, 0x00050048u, 0x0000000eu, 0x00000000u, 0x00000023u, 0x00000000u,
    0x00050048u, 0x0000000eu, 0x00000001u, 0x00000023u, 0x00000010u, 0x00040047u, 0x00000019u, 0x0000001eu,
    0x00000002u, 0x00030047u, 0x00000024u, 0x00000002u, 0x00050048u, 0x00000024u, 0x00000000u, 0x0000000bu,
    0x00000000u, 0x00050048u, 0x00000024u, 0x00000001u, 0x0000000bu, 0x00000001u, 0x00050048u, 0x00000024u,
    0x00000002u, 0x0000000bu, 0x00000003u, 0x00050048u, 0x00000024u, 0x00000003u, 0x0000000bu, 0x00000004u,
    0x00030047u, 0x00000028u, 0x00000002u, 0x00040048u, 0x00000028u, 0x00000000u, 0x00000005u, 0x00050048u,
    0x00000028u, 0x00000000u, 0x00000007u, 0x00000010u, 0x00050048u, 0x00000028u, 0x00000000u, 0x00000023u,
    0x00000000u, 0x00050048u, 0x00000028u, 0x00000001u, 0x00000023u, 0x00000040u, 0x00040047u, 0x0000002au,
    0x00000021u, 0x00000000u, 0x00040047u, 0x0000002au, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000038u,
    0x0000001eu, 0x00000000u, 0x00040047u, 0x00000039u, 0x0000001eu, 0x00000003u, 0x00040047u, 0x0000003cu,
    0x0000001eu, 0x00000001u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u,
    0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000003u, 0x00040020u, 0x00000008u,
    0x00000007u, 0x00000007u, 0x00040020u, 0x0000000au, 0x00000001u, 0x00000007u, 0x0004003bu, 0x0000000au,
    0x0000000bu, 0x00000001u, 0x00040017u, 0x0000000du, 0x00000006u, 0x00000004u, 0x0004001eu, 0x0000000eu,
    0x0000000du, 0x0000000du, 0x00040020u, 0x0000000fu, 0x00000009u, 0x0000000eu, 0x0004003bu, 0x0000000fu,
    0x00000010u, 0x00000009u, 0x00040015u, 0x00000011u, 0x00000020u, 0x00000001u, 0x0004002bu, 0x00000011u,
    0x00000012u, 0x00000000u, 0x00040015u, 0x00000013u, 0x00000020u, 0x00000000u, 0x0004002bu, 0x00000013u,
    0x00000014u, 0x00000003u, 0x00040020u, 0x00000015u, 0x00000009u, 0x00000006u, 0x0004003bu, 0x0000000au,
    0x00000019u, 0x00000001u, 0x0004002bu, 0x00000011u, 0x0000001cu, 0x00000001u, 0x00040020u, 0x0000001du,
    0x00000009u, 0x0000000du, 0x0004002bu, 0x00000013u, 0x00000022u, 0x00000001u, 0x0004001cu, 0x00000023u,
    0x00000006u, 0x00000022u, 0x0006001eu, 0x00000024u, 0x0000000du, 0x00000006u, 0x00000023u, 0x00000023u,
    0x00040020u, 0x00000025u, 0x00000003u, 0x00000024u, 0x0004003bu, 0x00000025u, 0x00000026u, 0x00000003u,
    0x00040018u, 0x00000027u, 0x0000000du, 0x00000004u, 0x0004001eu, 0x00000028u, 0x00000027u, 0x0000000du,
    0x00040020u, 0x00000029u, 0x00000002u, 0x00000028u, 0x0004003bu, 0x00000029u, 0x0000002au, 0x00000002u,
    0x00040020u, 0x0000002bu, 0x00000002u, 0x00000027u, 0x0004002bu, 0x00000006u, 0x0000002fu, 0x3f800000u,
    0x00040020u, 0x00000035u, 0x00000003u, 0x0000000du, 0x00040020u, 0x00000037u, 0x00000003u, 0x00000007u,
    0x0004003bu, 0x00000037u, 0x00000038u, 0x00000003u, 0x0004003bu, 0x0000000au, 0x00000039u, 0x00000001u,
    0x00040020u, 0x0000003bu, 0x00000001u, 0x00000006u, 0x0004003bu, 0x0000003bu, 0x0000003cu, 0x00000001u,
    0x0004002bu, 0x00000013u, 0x00000043u, 0x00000000u, 0x00040020u, 0x00000044u, 0x00000002u, 0x00000006u,
    0x0004002bu, 0x00000006u, 0x00000047u, 0x00000000u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u,
    0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003bu, 0x00000008u, 0x00000009u, 0x00000007u, 0x0004003du,
    0x00000007u, 0x0000000cu, 0x0000000bu, 0x00060041u, 0x00000015u, 0x00000016u, 0x00000010u, 0x00000012u,
    0x00000014u, 0x0004003du, 0x00000006u, 0x00000017u, 0x00000016u, 0x0005008eu, 0x00000007u, 0x00000018u,
    0x0000000cu, 0x00000017u, 0x0004003du, 0x00000007u, 0x0000001au, 0x00000019u, 0x00050081u, 0x00000007u,
    0x0000001bu, 0x00000018u, 0x0000001au, 0x00050041u, 0x0000001du, 0x0000001eu, 0x00000010u, 0x0000001cu,
    0x0004003du, 0x0000000du, 0x0000001fu, 0x0000001eu, 0x0008004fu, 0x00000007u, 0x00000020u, 0x0000001fu,
    0x0000001fu, 0x00000000u, 0x00000001u, 0x00000002u, 0x00050081u, 0x00000007u, 0x00000021u, 0x0000001bu,
    0x00000020u, 0x0003003eu, 0x00000009u, 0x00000021u, 0x00050041u, 0x0000002bu, 0x0000002cu, 0x0000002au,
    0x00000012u, 0x0004003du, 0x00000027u, 0x0000002du, 0x0000002cu, 0x0004003du, 0x00000007u, 0x0000002eu,
    0x00000009u, 0x00050051u, 0x00000006u, 0x00000030u, 0x0000002eu, 0x00000000u, 0x00050051u, 0x00000006u,
    0x00000031u, 0x0000002eu, 0x00000001u, 0x00050051u, 0x00000006u, 0x00000032u, 0x0000002eu, 0x00000002u,
    0x00070050u, 0x0000000du, 0x00000033u, 0x00000030u, 0x00000031u, 0x00000032u, 0x0000002fu, 0x00050091u,
    0x0000000du, 0x00000034u, 0x0000002du, 0x00000033u, 0x00050041u, 0x00000035u, 0x00000036u, 0x00000026u,
    0x00000012u, 0x0003003eu, 0x00000036u, 0x00000034u, 0x0004003du, 0x00000007u, 0x0000003au, 0x00000039u,
    0x0004003du, 0x00000006u, 0x0000003du, 0x0000003cu, 0x0005008eu, 0x00000007u, 0x0000003eu, 0x0000003au,
    0x0000003du, 0x00050041u, 0x0000001du, 0x0000003fu, 0x00000010u, 0x00000012u, 0x0004003du, 0x0000000du,
    0x00000040u, 0x0000003fu, 0x0008004fu, 0x00000007u, 0x00000041u, 0x00000040u, 0x00000040u, 0x00000000u,
    0x00000001u, 0x00000002u, 0x00050085u, 0x00000007u, 0x00000042u, 0x0000003eu, 0x00000041u, 0x00060041u,
    0x00000044u, 0x00000045u, 0x0000002au, 0x0000001cu, 0x00000043u, 0x0004003du, 0x00000006u, 0x00000046u,
    0x00000045u, 0x00050085u, 0x00000006u, 0x00000048u, 0x00000046u, 0x00000047u, 0x00060050u, 0x00000007u,
    0x00000049u, 0x00000048u, 0x00000048u, 0x00000048u, 0x00050081u, 0x00000007u, 0x0000004au, 0x00000042u,
    0x00000049u, 0x0003003eu, 0x00000038u, 0x0000004au, 0x000100fdu, 0x00010038u,
};

static const uint32_t kVoxelFragSpv[149] = {
    0x07230203u, 0x00010500u, 0x0008000bu, 0x00000017u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x0007000fu, 0x00000004u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00000009u, 0x0000000cu, 0x00030010u,
    0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du,
    0x00000000u, 0x00060005u, 0x00000009u, 0x4674756fu, 0x43676172u, 0x726f6c6fu, 0x00000000u, 0x00040005u,
    0x0000000cu, 0x6f436e69u, 0x00726f6cu, 0x00040047u, 0x00000009u, 0x0000001eu, 0x00000000u, 0x00040047u,
    0x0000000cu, 0x0000001eu, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u,
    0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00040020u,
    0x00000008u, 0x00000003u, 0x00000007u, 0x0004003bu, 0x00000008u, 0x00000009u, 0x00000003u, 0x00040017u,
    0x0000000au, 0x00000006u, 0x00000003u, 0x00040020u, 0x0000000bu, 0x00000001u, 0x0000000au, 0x0004003bu,
    0x0000000bu, 0x0000000cu, 0x00000001u, 0x0004002bu, 0x00000006u, 0x0000000eu, 0x00000000u, 0x0004002bu,
    0x00000006u, 0x0000000fu, 0x3f800000u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u,
    0x000200f8u, 0x00000005u, 0x0004003du, 0x0000000au, 0x0000000du, 0x0000000cu, 0x00060050u, 0x0000000au,
    0x00000010u, 0x0000000eu, 0x0000000eu, 0x0000000eu, 0x00060050u, 0x0000000au, 0x00000011u, 0x0000000fu,
    0x0000000fu, 0x0000000fu, 0x0008000cu, 0x0000000au, 0x00000012u, 0x00000001u, 0x0000002bu, 0x0000000du,
    0x00000010u, 0x00000011u, 0x00050051u, 0x00000006u, 0x00000013u, 0x00000012u, 0x00000000u, 0x00050051u,
    0x00000006u, 0x00000014u, 0x00000012u, 0x00000001u, 0x00050051u, 0x00000006u, 0x00000015u, 0x00000012u,
    0x00000002u, 0x00070050u, 0x00000007u, 0x00000016u, 0x00000013u, 0x00000014u, 0x00000015u, 0x0000000fu,
    0x0003003eu, 0x00000009u, 0x00000016u, 0x000100fdu, 0x00010038u,
};

typedef struct {
    float x, y, z;
    float shade;
} VoxelVertex;

typedef struct {
    float ox, oy, oz;
    float r, g, b;
} VoxelInstance;

typedef struct {
    float projView[16];
    float anim[4];
} FrameUBO;

typedef struct {
    float tintScale[4];
    float extraOffset[4];
} PushData;

typedef struct {
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
    PFN_vkEnumerateInstanceVersion EnumerateInstanceVersion;
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties;
    PFN_vkCreateInstance CreateInstance;
    PFN_vkDestroyInstance DestroyInstance;
    PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
    PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2;
    PFN_vkGetPhysicalDeviceFeatures2 GetPhysicalDeviceFeatures2;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties;
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties;
    PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
    PFN_vkCreateDevice CreateDevice;
    PFN_vkDestroyDevice DestroyDevice;
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR GetPhysicalDeviceSurfaceSupportKHR;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR GetPhysicalDeviceSurfaceCapabilitiesKHR;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR GetPhysicalDeviceSurfaceFormatsKHR;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR GetPhysicalDeviceSurfacePresentModesKHR;
    PFN_vkDestroySurfaceKHR DestroySurfaceKHR;
    PFN_GarnetCreateMetalSurfaceEXT CreateMetalSurfaceEXT;
    // Device functions
    PFN_vkGetDeviceQueue GetDeviceQueue;
    PFN_vkCreateSwapchainKHR CreateSwapchainKHR;
    PFN_vkDestroySwapchainKHR DestroySwapchainKHR;
    PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR;
    PFN_vkAcquireNextImageKHR AcquireNextImageKHR;
    PFN_vkQueuePresentKHR QueuePresentKHR;
    PFN_vkCreateImage CreateImage;
    PFN_vkDestroyImage DestroyImage;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
    PFN_vkBindImageMemory BindImageMemory;
    PFN_vkCreateImageView CreateImageView;
    PFN_vkDestroyImageView DestroyImageView;
    PFN_vkCreateBuffer CreateBuffer;
    PFN_vkDestroyBuffer DestroyBuffer;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
    PFN_vkBindBufferMemory BindBufferMemory;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkMapMemory MapMemory;
    PFN_vkUnmapMemory UnmapMemory;
    PFN_vkCreateShaderModule CreateShaderModule;
    PFN_vkDestroyShaderModule DestroyShaderModule;
    PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
    PFN_vkDestroyDescriptorSetLayout DestroyDescriptorSetLayout;
    PFN_vkCreateDescriptorPool CreateDescriptorPool;
    PFN_vkDestroyDescriptorPool DestroyDescriptorPool;
    PFN_vkAllocateDescriptorSets AllocateDescriptorSets;
    PFN_vkUpdateDescriptorSets UpdateDescriptorSets;
    PFN_vkCreatePipelineLayout CreatePipelineLayout;
    PFN_vkDestroyPipelineLayout DestroyPipelineLayout;
    PFN_vkCreateGraphicsPipelines CreateGraphicsPipelines;
    PFN_vkDestroyPipeline DestroyPipeline;
    PFN_vkCreateCommandPool CreateCommandPool;
    PFN_vkDestroyCommandPool DestroyCommandPool;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
    PFN_vkResetCommandBuffer ResetCommandBuffer;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkEndCommandBuffer EndCommandBuffer;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    PFN_vkCmdPipelineBarrier2KHR CmdPipelineBarrier2KHR;
    PFN_vkCmdBeginRenderingKHR CmdBeginRenderingKHR;
    PFN_vkCmdEndRenderingKHR CmdEndRenderingKHR;
    PFN_vkCmdSetViewport CmdSetViewport;
    PFN_vkCmdSetScissor CmdSetScissor;
    PFN_vkCmdBindPipeline CmdBindPipeline;
    PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets;
    PFN_vkCmdPushDescriptorSetKHR CmdPushDescriptorSetKHR;
    PFN_vkCmdPushConstants CmdPushConstants;
    PFN_vkCmdBindVertexBuffers CmdBindVertexBuffers;
    PFN_vkCmdBindIndexBuffer CmdBindIndexBuffer;
    PFN_vkCmdDrawIndexed CmdDrawIndexed;
    PFN_vkCmdBlitImage CmdBlitImage;
    PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
    PFN_vkCmdWriteTimestamp2KHR CmdWriteTimestamp2KHR;
    PFN_vkCmdWriteBufferMarker2AMD CmdWriteBufferMarker2AMD;
    PFN_vkCreateQueryPool CreateQueryPool;
    PFN_vkDestroyQueryPool DestroyQueryPool;
    PFN_vkResetQueryPool ResetQueryPool;
    PFN_vkGetQueryPoolResults GetQueryPoolResults;
    PFN_vkGetCalibratedTimestampsEXT GetCalibratedTimestampsEXT;
    PFN_vkCreateSemaphore CreateSemaphore;
    PFN_vkDestroySemaphore DestroySemaphore;
    PFN_vkWaitSemaphores WaitSemaphores;
    PFN_vkCreateFence CreateFence;
    PFN_vkDestroyFence DestroyFence;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkResetFences ResetFences;
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkQueueSubmit2KHR QueueSubmit2KHR;
    PFN_vkDeviceWaitIdle DeviceWaitIdle;
} VkFns;

typedef struct {
    VkImage colorImage;
    VkDeviceMemory colorMem;
    VkImageView colorView;
    VkImage depthImage;
    VkDeviceMemory depthMem;
    VkImageView depthView;
    VkExtent2D extent;
    bool initialized;
} OffscreenTarget;

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *mapped;
    VkDeviceSize size;
} HostBuf;

typedef struct {
    VkSwapchainKHR handle;
    VkFormat colorFormat;
    VkColorSpaceKHR colorSpace;
    VkExtent2D extent;
    uint32_t imageCount;
    VkImage *images;
    VkImageView *views;
    VkImage depthImage;
    VkDeviceMemory depthMem;
    VkImageView depthView;
    VkFormat depthFormat;
    VkImageAspectFlags depthAspect;
} SwapBundle;

static int fail_msg(const char *msg) {
    fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: %s\n", msg);
    return 1;
}

#define VK_CHECK(call, label) do { \
    VkResult _r = (call); \
    if (_r != VK_SUCCESS) { \
        fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: %s returned VkResult %d\n", (label), (int)_r); \
        return 1; \
    } \
} while (0)

#define LOAD_INST_FN(f, inst, name) do { \
    (f)->name = (PFN_vk##name)(f)->GetInstanceProcAddr((inst), "vk" #name); \
    if (!(f)->name) { \
        fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: missing instance proc vk%s\n", #name); \
        return 1; \
    } \
} while (0)

#define LOAD_DEV_FN(f, dev, name) do { \
    (f)->name = (PFN_vk##name)(f)->GetDeviceProcAddr((dev), "vk" #name); \
    if (!(f)->name) { \
        fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: missing device proc vk%s\n", #name); \
        return 1; \
    } \
} while (0)

static void pump_runloop(double seconds) {
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:seconds];
    for (;;) {
        NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                         untilDate:until
                                            inMode:NSDefaultRunLoopMode
                                           dequeue:YES];
        if (!ev) break;
        [NSApp sendEvent:ev];
        until = [NSDate dateWithTimeIntervalSinceNow:0.0];
    }
    [NSApp updateWindows];
}

static void *open_vulkan_loader(const char *override_path, const char **used_path) {
    const char *env_path = getenv("GARNET_VULKAN_LIB");
    const char *candidates[] = {
        override_path,
        env_path,
        "/usr/local/lib/libvulkan.1.dylib",
        "/opt/homebrew/lib/libvulkan.1.dylib",
        "libvulkan.1.dylib",
        "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/vulkan/libvulkan_radeon.dylib",
        "/Library/Frameworks/GarnetVulkan/libvulkan_radeon.dylib",
    };
    size_t n = sizeof(candidates) / sizeof(candidates[0]);
    for (size_t i = 0; i < n; i++) {
        if (!candidates[i] || !candidates[i][0]) continue;
        void *h = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        if (h) {
            *used_path = candidates[i];
            return h;
        }
    }
    return NULL;
}

static bool has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) return true;
    }
    return false;
}

static bool contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle) return false;
    size_t nlen = strlen(needle);
    if (nlen == 0) return true;
    for (const char *p = hay; *p; p++) {
        size_t j = 0;
        while (j < nlen && p[j]) {
            char a = p[j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            j++;
        }
        if (j == nlen) return true;
    }
    return false;
}

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties *mp,
                              uint32_t type_bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & req) == req) {
            return i;
        }
    }
    return UINT32_MAX;
}

static int create_host_buf(const VkFns *vk, VkDevice dev,
                           const VkPhysicalDeviceMemoryProperties *mp,
                           VkDeviceSize size, VkBufferUsageFlags usage, HostBuf *out) {
    memset(out, 0, sizeof(*out));
    out->size = size;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VK_CHECK(vk->CreateBuffer(dev, &bci, NULL, &out->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    vk->GetBufferMemoryRequirements(dev, out->buf, &req);
    uint32_t mt = find_mem_type(mp, req.memoryTypeBits,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) return fail_msg("no host-visible coherent memory type");
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = mt,
    };
    VK_CHECK(vk->AllocateMemory(dev, &mai, NULL, &out->mem), "vkAllocateMemory(buf)");
    VK_CHECK(vk->BindBufferMemory(dev, out->buf, out->mem, 0), "vkBindBufferMemory");
    VK_CHECK(vk->MapMemory(dev, out->mem, 0, size, 0, &out->mapped), "vkMapMemory");
    return 0;
}

static void destroy_host_buf(const VkFns *vk, VkDevice dev, HostBuf *b) {
    if (!b) return;
    if (b->mapped) vk->UnmapMemory(dev, b->mem);
    if (b->buf) vk->DestroyBuffer(dev, b->buf, NULL);
    if (b->mem) vk->FreeMemory(dev, b->mem, NULL);
    memset(b, 0, sizeof(*b));
}

static void destroy_swap_bundle(const VkFns *vk, VkDevice dev, SwapBundle *sb, bool keep_handle) {
    if (!sb) return;
    if (sb->depthView) vk->DestroyImageView(dev, sb->depthView, NULL);
    if (sb->depthImage) vk->DestroyImage(dev, sb->depthImage, NULL);
    if (sb->depthMem) vk->FreeMemory(dev, sb->depthMem, NULL);
    sb->depthView = VK_NULL_HANDLE;
    sb->depthImage = VK_NULL_HANDLE;
    sb->depthMem = VK_NULL_HANDLE;
    if (sb->views) {
        for (uint32_t i = 0; i < sb->imageCount; i++) {
            if (sb->views[i]) vk->DestroyImageView(dev, sb->views[i], NULL);
        }
        free(sb->views);
        sb->views = NULL;
    }
    free(sb->images);
    sb->images = NULL;
    sb->imageCount = 0;
    if (!keep_handle && sb->handle) {
        vk->DestroySwapchainKHR(dev, sb->handle, NULL);
        sb->handle = VK_NULL_HANDLE;
    }
}

static int create_swap_bundle(const VkFns *vk, VkPhysicalDevice phys, VkDevice dev,
                              VkSurfaceKHR surface, const VkPhysicalDeviceMemoryProperties *mp,
                              uint32_t req_w, uint32_t req_h,
                              VkSurfaceFormatKHR fmt, VkPresentModeKHR mode,
                              VkFormat depthFmt, VkImageAspectFlags depthAspect,
                              uint32_t gfxFamily, uint32_t presentFamily,
                              bool transfer_dst_only,
                              SwapBundle *sb) {
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(vk->GetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps),
             "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == UINT32_MAX || ext.height == UINT32_MAX || ext.width == 0 || ext.height == 0) {
        ext.width = req_w;
        ext.height = req_h;
        if (ext.width < caps.minImageExtent.width) ext.width = caps.minImageExtent.width;
        if (ext.width > caps.maxImageExtent.width) ext.width = caps.maxImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
    uint32_t imgCount = transfer_dst_only
        ? (caps.minImageCount > 3u ? caps.minImageCount : 3u)
        : (caps.minImageCount + 1u);
    if (caps.maxImageCount > 0 && imgCount > caps.maxImageCount) imgCount = caps.maxImageCount;

    // Official MC 26 VulkanGpuSurface uses TRANSFER_DST only (blits from MainTarget);
    // VulkanMod renders directly to swapchain (COLOR_ATTACHMENT | SAMPLED).
    // TRANSFER_SRC is requested in both modes solely for our staging readback oracle.
    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (transfer_dst_only) {
        usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    } else {
        usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (caps.supportedUsageFlags & VK_IMAGE_USAGE_SAMPLED_BIT) {
            usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        }
    }
    if ((caps.supportedUsageFlags & usage) != usage) {
        fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: surface supportedUsageFlags=0x%x missing 0x%x\n",
                caps.supportedUsageFlags, usage);
        return 1;
    }

    VkSwapchainKHR oldSw = sb->handle;
    destroy_swap_bundle(vk, dev, sb, true);

    uint32_t qf[2] = { gfxFamily, presentFamily };
    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface,
        .minImageCount = imgCount,
        .imageFormat = fmt.format,
        .imageColorSpace = fmt.colorSpace,
        .imageExtent = ext,
        .imageArrayLayers = 1,
        .imageUsage = usage,
        .imageSharingMode = (gfxFamily == presentFamily)
            ? VK_SHARING_MODE_EXCLUSIVE : VK_SHARING_MODE_CONCURRENT,
        .queueFamilyIndexCount = (gfxFamily == presentFamily) ? 0u : 2u,
        .pQueueFamilyIndices = (gfxFamily == presentFamily) ? NULL : qf,
        .preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform,
        .compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
            ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        .presentMode = mode,
        .clipped = VK_TRUE,
        .oldSwapchain = oldSw,
    };
    VkSwapchainKHR newSw = VK_NULL_HANDLE;
    VK_CHECK(vk->CreateSwapchainKHR(dev, &sci, NULL, &newSw), "vkCreateSwapchainKHR");
    if (oldSw) vk->DestroySwapchainKHR(dev, oldSw, NULL);

    sb->handle = newSw;
    sb->colorFormat = fmt.format;
    sb->colorSpace = fmt.colorSpace;
    sb->extent = ext;
    sb->depthFormat = depthFmt;
    sb->depthAspect = depthAspect;

    VK_CHECK(vk->GetSwapchainImagesKHR(dev, sb->handle, &sb->imageCount, NULL), "vkGetSwapchainImagesKHR(count)");
    if (sb->imageCount == 0) return fail_msg("swapchain returned 0 images");
    sb->images = calloc(sb->imageCount, sizeof(VkImage));
    if (!sb->images) return fail_msg("OOM allocating swapchain images");
    VK_CHECK(vk->GetSwapchainImagesKHR(dev, sb->handle, &sb->imageCount, sb->images), "vkGetSwapchainImagesKHR");

    if (!transfer_dst_only) {
        sb->views = calloc(sb->imageCount, sizeof(VkImageView));
        if (!sb->views) return fail_msg("OOM allocating swapchain views");
        for (uint32_t i = 0; i < sb->imageCount; i++) {
            VkImageViewCreateInfo ivci = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = sb->images[i],
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = sb->colorFormat,
                .subresourceRange = {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0, .levelCount = 1,
                    .baseArrayLayer = 0, .layerCount = 1,
                },
            };
            VK_CHECK(vk->CreateImageView(dev, &ivci, NULL, &sb->views[i]), "vkCreateImageView(color)");
        }

        VkImageCreateInfo dci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = depthFmt,
            .extent = { ext.width, ext.height, 1 },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        VK_CHECK(vk->CreateImage(dev, &dci, NULL, &sb->depthImage), "vkCreateImage(depth)");
        VkMemoryRequirements dreq;
        vk->GetImageMemoryRequirements(dev, sb->depthImage, &dreq);
        uint32_t dmt = find_mem_type(mp, dreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (dmt == UINT32_MAX) dmt = find_mem_type(mp, dreq.memoryTypeBits, 0);
        if (dmt == UINT32_MAX) return fail_msg("no memory type for depth image");
        VkMemoryAllocateInfo dmai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = dreq.size,
            .memoryTypeIndex = dmt,
        };
        VK_CHECK(vk->AllocateMemory(dev, &dmai, NULL, &sb->depthMem), "vkAllocateMemory(depth)");
        VK_CHECK(vk->BindImageMemory(dev, sb->depthImage, sb->depthMem, 0), "vkBindImageMemory(depth)");
        VkImageViewCreateInfo divci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = sb->depthImage,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = depthFmt,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
                .baseMipLevel = 0, .levelCount = 1,
                .baseArrayLayer = 0, .layerCount = 1,
            },
        };
        VK_CHECK(vk->CreateImageView(dev, &divci, NULL, &sb->depthView), "vkCreateImageView(depth)");
    }
    printf("SWAPCHAIN: extent=%ux%u images=%u colorFmt=%d depthFmt=%d usage=0x%x (mode=%s sampled=%s)\n",
           ext.width, ext.height, sb->imageCount, (int)sb->colorFormat, (int)depthFmt, usage,
           transfer_dst_only ? "mc26-transfer-dst" : "vulkanmod-direct",
           (usage & VK_IMAGE_USAGE_SAMPLED_BIT) ? "yes" : "no");
    return 0;
}

static void destroy_offscreen_target(const VkFns *vk, VkDevice dev, OffscreenTarget *ot) {
    if (!ot) return;
    if (ot->depthView) vk->DestroyImageView(dev, ot->depthView, NULL);
    if (ot->depthImage) vk->DestroyImage(dev, ot->depthImage, NULL);
    if (ot->depthMem) vk->FreeMemory(dev, ot->depthMem, NULL);
    if (ot->colorView) vk->DestroyImageView(dev, ot->colorView, NULL);
    if (ot->colorImage) vk->DestroyImage(dev, ot->colorImage, NULL);
    if (ot->colorMem) vk->FreeMemory(dev, ot->colorMem, NULL);
    memset(ot, 0, sizeof(*ot));
}

static int create_offscreen_target(const VkFns *vk, VkDevice dev,
                                   const VkPhysicalDeviceMemoryProperties *mp,
                                   VkExtent2D ext, OffscreenTarget *ot) {
    destroy_offscreen_target(vk, dev, ot);
    ot->extent = ext;

    VkImageCreateInfo cci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { ext.width, ext.height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_CHECK(vk->CreateImage(dev, &cci, NULL, &ot->colorImage), "vkCreateImage(mc26-color)");
    VkMemoryRequirements creq;
    vk->GetImageMemoryRequirements(dev, ot->colorImage, &creq);
    uint32_t cmt = find_mem_type(mp, creq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (cmt == UINT32_MAX) cmt = find_mem_type(mp, creq.memoryTypeBits, 0);
    if (cmt == UINT32_MAX) return fail_msg("no memory type for mc26 offscreen color");
    VkMemoryAllocateInfo cmai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = creq.size,
        .memoryTypeIndex = cmt,
    };
    VK_CHECK(vk->AllocateMemory(dev, &cmai, NULL, &ot->colorMem), "vkAllocateMemory(mc26-color)");
    VK_CHECK(vk->BindImageMemory(dev, ot->colorImage, ot->colorMem, 0), "vkBindImageMemory(mc26-color)");
    VkImageViewCreateInfo civci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = ot->colorImage,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    VK_CHECK(vk->CreateImageView(dev, &civci, NULL, &ot->colorView), "vkCreateImageView(mc26-color)");

    VkImageCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_D32_SFLOAT,
        .extent = { ext.width, ext.height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_CHECK(vk->CreateImage(dev, &dci, NULL, &ot->depthImage), "vkCreateImage(mc26-depth)");
    VkMemoryRequirements dreq;
    vk->GetImageMemoryRequirements(dev, ot->depthImage, &dreq);
    uint32_t dmt = find_mem_type(mp, dreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (dmt == UINT32_MAX) dmt = find_mem_type(mp, dreq.memoryTypeBits, 0);
    if (dmt == UINT32_MAX) return fail_msg("no memory type for mc26 offscreen depth");
    VkMemoryAllocateInfo dmai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = dreq.size,
        .memoryTypeIndex = dmt,
    };
    VK_CHECK(vk->AllocateMemory(dev, &dmai, NULL, &ot->depthMem), "vkAllocateMemory(mc26-depth)");
    VK_CHECK(vk->BindImageMemory(dev, ot->depthImage, ot->depthMem, 0), "vkBindImageMemory(mc26-depth)");
    VkImageViewCreateInfo divci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = ot->depthImage,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_D32_SFLOAT,
        .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 },
    };
    VK_CHECK(vk->CreateImageView(dev, &divci, NULL, &ot->depthView), "vkCreateImageView(mc26-depth)");
    ot->initialized = false;
    return 0;
}

static bool check_pixel_rgb(const uint8_t *rgba_or_bgra, bool is_bgra,
                            uint32_t w, uint32_t h, float ndc_x, float ndc_y,
                            uint8_t er, uint8_t eg, uint8_t eb, int tol, const char *label) {
    uint32_t px = (uint32_t)(((ndc_x * 0.5f) + 0.5f) * (float)w);
    uint32_t py = (uint32_t)(((ndc_y * 0.5f) + 0.5f) * (float)h);
    if (px >= w) px = w - 1;
    if (py >= h) py = h - 1;
    const uint8_t *p = rgba_or_bgra + ((size_t)py * (size_t)w + (size_t)px) * 4u;
    uint8_t r = is_bgra ? p[2] : p[0];
    uint8_t g = p[1];
    uint8_t b = is_bgra ? p[0] : p[2];
    int dr = abs((int)r - (int)er);
    int dg = abs((int)g - (int)eg);
    int db = abs((int)b - (int)eb);
    bool ok = (dr <= tol && dg <= tol && db <= tol);
    printf("ORACLE %-16s (%ux%u @ %u,%u): got=(%u,%u,%u) exp=(%u,%u,%u) tol=%d -> %s\n",
           label, w, h, px, py, r, g, b, er, eg, eb, tol, ok ? "OK" : "MISMATCH");
    return ok;
}

static void cmd_img_barrier(const VkFns *vk, VkCommandBuffer cmd, VkImage img,
                            VkImageAspectFlags aspect,
                            VkImageLayout oldL, VkImageLayout newL,
                            VkAccessFlags srcA, VkAccessFlags dstA,
                            VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) {
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = srcA,
        .dstAccessMask = dstA,
        .oldLayout = oldL,
        .newLayout = newL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = {
            .aspectMask = aspect,
            .baseMipLevel = 0, .levelCount = 1,
            .baseArrayLayer = 0, .layerCount = 1,
        },
    };
    vk->CmdPipelineBarrier(cmd, srcS, dstS, 0, 0, NULL, 0, NULL, 1, &b);
}

static int render_phase(const VkFns *vk, VkDevice dev, VkQueue gfxQ, VkQueue presentQ,
                        const SwapBundle *sb, VkPipeline pipe, VkPipelineLayout pipeLayout,
                        VkDescriptorSet descSet, HostBuf *uboBuf, HostBuf *vboBuf,
                        HostBuf *iboBuf, HostBuf *instBuf, HostBuf *readbackBuf,
                        VkCommandBuffer cmd, VkSemaphore imgAvail, VkSemaphore renderDone,
                        VkFence fence, int nframes, const char *phase_name) {
    bool is_bgra = (sb->colorFormat == VK_FORMAT_B8G8R8A8_UNORM ||
                    sb->colorFormat == VK_FORMAT_B8G8R8A8_SRGB);
    for (int f = 0; f < nframes; f++) {
        bool do_readback = (f == nframes - 1);
        uint32_t imgIdx = 0;
        VkResult ar = vk->AcquireNextImageKHR(dev, sb->handle, 5000000000ull,
                                              imgAvail, VK_NULL_HANDLE, &imgIdx);
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) {
            fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: %s frame %d AcquireNextImageKHR=%d\n",
                    phase_name, f, (int)ar);
            return 1;
        }

        FrameUBO ubo;
        memset(&ubo, 0, sizeof(ubo));
        ubo.projView[0] = 1.0f;
        ubo.projView[5] = 1.0f;
        ubo.projView[10] = 1.0f;
        ubo.projView[15] = 1.0f;
        ubo.anim[0] = (float)f;
        memcpy(uboBuf->mapped, &ubo, sizeof(ubo));

        PushData pc = {
            .tintScale = { 1.0f, 1.0f, 1.0f, 1.0f },
            .extraOffset = { 0.0f, do_readback ? 0.0f : (0.03f * sinf((float)f * 1.1f)), 0.0f, 0.0f },
        };

        VK_CHECK(vk->ResetFences(dev, 1, &fence), "vkResetFences");
        VK_CHECK(vk->ResetCommandBuffer(cmd, 0), "vkResetCommandBuffer");
        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        VK_CHECK(vk->BeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");

        cmd_img_barrier(vk, cmd, sb->images[imgIdx], VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        cmd_img_barrier(vk, cmd, sb->depthImage, sb->depthAspect,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                        0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);

        VkRenderingAttachmentInfoKHR colorAtt = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR,
            .imageView = sb->views[imgIdx],
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = { .color = { .float32 = { 20.0f / 255.0f, 32.0f / 255.0f, 52.0f / 255.0f, 1.0f } } },
        };
        VkRenderingAttachmentInfoKHR depthAtt = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR,
            .imageView = sb->depthView,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .clearValue = { .depthStencil = { .depth = 1.0f, .stencil = 0 } },
        };
        VkRenderingInfoKHR ri = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO_KHR,
            .renderArea = { .offset = { 0, 0 }, .extent = sb->extent },
            .layerCount = 1,
            .colorAttachmentCount = 1,
            .pColorAttachments = &colorAtt,
            .pDepthAttachment = &depthAtt,
        };
        vk->CmdBeginRenderingKHR(cmd, &ri);

        VkViewport vp = {
            .x = 0.0f, .y = 0.0f,
            .width = (float)sb->extent.width,
            .height = (float)sb->extent.height,
            .minDepth = 0.0f, .maxDepth = 1.0f,
        };
        VkRect2D sc = { .offset = { 0, 0 }, .extent = sb->extent };
        vk->CmdSetViewport(cmd, 0, 1, &vp);
        vk->CmdSetScissor(cmd, 0, 1, &sc);
        vk->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout,
                                  0, 1, &descSet, 0, NULL);
        vk->CmdPushConstants(cmd, pipeLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
        VkBuffer vbs[2] = { vboBuf->buf, instBuf->buf };
        VkDeviceSize offs[2] = { 0, 0 };
        vk->CmdBindVertexBuffers(cmd, 0, 2, vbs, offs);
        vk->CmdBindIndexBuffer(cmd, iboBuf->buf, 0, VK_INDEX_TYPE_UINT16);
        vk->CmdDrawIndexed(cmd, 36, 4, 0, 0, 0);

        vk->CmdEndRenderingKHR(cmd);

        if (do_readback) {
            cmd_img_barrier(vk, cmd, sb->images[imgIdx], VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                            VK_ACCESS_TRANSFER_READ_BIT,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy region = {
                .bufferOffset = 0,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource = {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1,
                },
                .imageOffset = { 0, 0, 0 },
                .imageExtent = { sb->extent.width, sb->extent.height, 1 },
            };
            vk->CmdCopyImageToBuffer(cmd, sb->images[imgIdx],
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     readbackBuf->buf, 1, &region);
            cmd_img_barrier(vk, cmd, sb->images[imgIdx], VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                            VK_ACCESS_TRANSFER_READ_BIT, 0,
                            VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        } else {
            cmd_img_barrier(vk, cmd, sb->images[imgIdx], VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        }

        VK_CHECK(vk->EndCommandBuffer(cmd), "vkEndCommandBuffer");

        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &imgAvail,
            .pWaitDstStageMask = &waitStage,
            .commandBufferCount = 1,
            .pCommandBuffers = &cmd,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &renderDone,
        };
        VK_CHECK(vk->QueueSubmit(gfxQ, 1, &si, fence), "vkQueueSubmit");
        VK_CHECK(vk->WaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull), "vkWaitForFences");

        if (do_readback) {
            const uint8_t *px = (const uint8_t *)readbackBuf->mapped;
            bool ok = true;
            ok &= check_pixel_rgb(px, is_bgra, sb->extent.width, sb->extent.height,
                                  0.00f, 0.00f, 26, 217, 64, 10, "depth-near-green");
            ok &= check_pixel_rgb(px, is_bgra, sb->extent.width, sb->extent.height,
                                  0.20f, 0.00f, 230, 38, 38, 10, "depth-far-red");
            ok &= check_pixel_rgb(px, is_bgra, sb->extent.width, sb->extent.height,
                                  -0.55f, -0.50f, 38, 204, 230, 10, "ul-cyan");
            ok &= check_pixel_rgb(px, is_bgra, sb->extent.width, sb->extent.height,
                                  0.55f, -0.50f, 242, 179, 38, 10, "ur-amber");
            ok &= check_pixel_rgb(px, is_bgra, sb->extent.width, sb->extent.height,
                                  -0.85f, 0.85f, 20, 32, 52, 8, "bg-clear");
            if (!ok) {
                fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: %s readback oracle mismatch\n", phase_name);
                return 1;
            }
        }

        VkPresentInfoKHR pi = {
            .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &renderDone,
            .swapchainCount = 1,
            .pSwapchains = &sb->handle,
            .pImageIndices = &imgIdx,
        };
        VkResult pr = vk->QueuePresentKHR(presentQ, &pi);
        if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) {
            fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: %s frame %d QueuePresentKHR=%d\n",
                    phase_name, f, (int)pr);
            return 1;
        }
        pump_runloop(0.015);
    }
    printf("PHASE %-10s: %d frames presented and verified @ %ux%u\n",
           phase_name, nframes, sb->extent.width, sb->extent.height);
    return 0;
}

static void cmd_img_barrier2(const VkFns *vk, VkCommandBuffer cmd, VkImage img,
                             VkImageAspectFlags aspect,
                             VkImageLayout oldL, VkImageLayout newL,
                             VkAccessFlags2 srcA, VkAccessFlags2 dstA,
                             VkPipelineStageFlags2 srcS, VkPipelineStageFlags2 dstS) {
    VkImageMemoryBarrier2KHR b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR,
        .srcStageMask = srcS,
        .srcAccessMask = srcA,
        .dstStageMask = dstS,
        .dstAccessMask = dstA,
        .oldLayout = oldL,
        .newLayout = newL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { aspect, 0, 1, 0, 1 },
    };
    VkDependencyInfoKHR dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR,
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &b,
    };
    vk->CmdPipelineBarrier2KHR(cmd, &dep);
}

// Exercises official Minecraft 26.x RenderPearl Vulkan frame path:
// offscreen MainTarget (RGBA8_UNORM + D32_SFLOAT in GENERAL), VK_KHR_push_descriptor,
// VK_EXT_vertex_attribute_divisor pipeline, VK_KHR_synchronization2 barriers + QueueSubmit2KHR,
// timelineSemaphore wait, optional VK_AMD_buffer_marker + hostQueryReset timestamp2, and
// Y-flipped vkCmdBlitImage into a TRANSFER_DST swapchain image.
static int render_phase_mc26(const VkFns *vk, VkDevice dev, VkQueue gfxQ, VkQueue presentQ,
                             const SwapBundle *sb, OffscreenTarget *ot,
                             VkPipeline pipe, VkPipelineLayout pipeLayout,
                             HostBuf *uboBuf, HostBuf *vboBuf, HostBuf *iboBuf, HostBuf *instBuf,
                             HostBuf *readbackBuf, HostBuf *markerBuf,
                             VkQueryPool tsPool, VkCommandBuffer cmd,
                             VkSemaphore imgAvail, VkSemaphore renderDone,
                             VkSemaphore timelineSem, uint64_t *timelineVal,
                             int nframes, const char *phase_name) {
    bool is_bgra = (sb->colorFormat == VK_FORMAT_B8G8R8A8_UNORM ||
                    sb->colorFormat == VK_FORMAT_B8G8R8A8_SRGB);
    for (int f = 0; f < nframes; f++) {
        bool do_readback = (f == nframes - 1);
        uint32_t imgIdx = 0;
        VkResult ar = vk->AcquireNextImageKHR(dev, sb->handle, 5000000000ull,
                                              imgAvail, VK_NULL_HANDLE, &imgIdx);
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) {
            fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: %s frame %d AcquireNextImageKHR=%d\n",
                    phase_name, f, (int)ar);
            return 1;
        }

        FrameUBO ubo;
        memset(&ubo, 0, sizeof(ubo));
        ubo.projView[0] = 1.0f;
        ubo.projView[5] = 1.0f;
        ubo.projView[10] = 1.0f;
        ubo.projView[15] = 1.0f;
        ubo.anim[0] = (float)f;
        memcpy(uboBuf->mapped, &ubo, sizeof(ubo));

        PushData pc = {
            .tintScale = { 1.0f, 1.0f, 1.0f, 1.0f },
            .extraOffset = { 0.0f, do_readback ? 0.0f : (0.03f * sinf((float)f * 1.1f)), 0.0f, 0.0f },
        };

        if (markerBuf && markerBuf->mapped) {
            uint32_t *mk = (uint32_t *)markerBuf->mapped;
            mk[0] = 0u;
            mk[1] = 0u;
        }
        vk->ResetQueryPool(dev, tsPool, 0, 2);
        VK_CHECK(vk->ResetCommandBuffer(cmd, 0), "vkResetCommandBuffer(mc26)");
        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        VK_CHECK(vk->BeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer(mc26)");

        if (markerBuf && vk->CmdWriteBufferMarker2AMD) {
            vk->CmdWriteBufferMarker2AMD(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT_KHR,
                                         markerBuf->buf, 0, 0x11223344u);
        }
        vk->CmdWriteTimestamp2KHR(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT_KHR, tsPool, 0);

        VkImageLayout prevLayout = ot->initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
        cmd_img_barrier2(vk, cmd, ot->colorImage, VK_IMAGE_ASPECT_COLOR_BIT,
                         prevLayout, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT_KHR,
                         VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT_KHR,
                         VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT_KHR);
        cmd_img_barrier2(vk, cmd, ot->depthImage, VK_IMAGE_ASPECT_DEPTH_BIT,
                         prevLayout, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT_KHR |
                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT_KHR,
                         VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT_KHR,
                         VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT_KHR);
        ot->initialized = true;

        VkRenderingAttachmentInfoKHR colorAtt = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR,
            .imageView = ot->colorView,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = { .color = { .float32 = { 20.0f / 255.0f, 32.0f / 255.0f, 52.0f / 255.0f, 1.0f } } },
        };
        VkRenderingAttachmentInfoKHR depthAtt = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR,
            .imageView = ot->depthView,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .clearValue = { .depthStencil = { .depth = 1.0f, .stencil = 0 } },
        };
        VkRenderingInfoKHR ri = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO_KHR,
            .renderArea = { .offset = { 0, 0 }, .extent = sb->extent },
            .layerCount = 1,
            .colorAttachmentCount = 1,
            .pColorAttachments = &colorAtt,
            .pDepthAttachment = &depthAtt,
        };
        vk->CmdBeginRenderingKHR(cmd, &ri);

        VkViewport vp = {
            .x = 0.0f, .y = 0.0f,
            .width = (float)sb->extent.width,
            .height = (float)sb->extent.height,
            .minDepth = 0.0f, .maxDepth = 1.0f,
        };
        VkRect2D sc = { .offset = { 0, 0 }, .extent = sb->extent };
        vk->CmdSetViewport(cmd, 0, 1, &vp);
        vk->CmdSetScissor(cmd, 0, 1, &sc);
        vk->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);

        VkDescriptorBufferInfo dbi = { .buffer = uboBuf->buf, .offset = 0, .range = sizeof(FrameUBO) };
        VkWriteDescriptorSet wds = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .pBufferInfo = &dbi,
        };
        vk->CmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout, 0, 1, &wds);
        vk->CmdPushConstants(cmd, pipeLayout, VK_SHADER_STAGE_ALL_GRAPHICS, 0, sizeof(pc), &pc);
        VkBuffer vbs[2] = { vboBuf->buf, instBuf->buf };
        VkDeviceSize offs[2] = { 0, 0 };
        vk->CmdBindVertexBuffers(cmd, 0, 2, vbs, offs);
        vk->CmdBindIndexBuffer(cmd, iboBuf->buf, 0, VK_INDEX_TYPE_UINT16);
        vk->CmdDrawIndexed(cmd, 36, 4, 0, 0, 0);
        vk->CmdEndRenderingKHR(cmd);

        // Blit offscreen MainTarget (RGBA8_UNORM, GENERAL) -> swapchain (TRANSFER_DST, Y-flipped)
        // matching VulkanGpuSurface.blitFromTexture.
        cmd_img_barrier2(vk, cmd, ot->colorImage, VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT_KHR,
                         VK_ACCESS_2_TRANSFER_READ_BIT_KHR,
                         VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT_KHR,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR);
        cmd_img_barrier2(vk, cmd, sb->images[imgIdx], VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         0, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
                         VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT_KHR,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR);

        VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { { 0, 0, 0 }, { (int32_t)sb->extent.width, (int32_t)sb->extent.height, 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { { 0, (int32_t)sb->extent.height, 0 }, { (int32_t)sb->extent.width, 0, 1 } },
        };
        vk->CmdBlitImage(cmd, ot->colorImage, VK_IMAGE_LAYOUT_GENERAL,
                         sb->images[imgIdx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         1, &blit, VK_FILTER_NEAREST);

        if (do_readback) {
            cmd_img_barrier2(vk, cmd, sb->images[imgIdx], VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR, VK_ACCESS_2_TRANSFER_READ_BIT_KHR,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR);
            VkBufferImageCopy region = {
                .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .imageOffset = { 0, 0, 0 },
                .imageExtent = { sb->extent.width, sb->extent.height, 1 },
            };
            vk->CmdCopyImageToBuffer(cmd, sb->images[imgIdx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     readbackBuf->buf, 1, &region);
            cmd_img_barrier2(vk, cmd, sb->images[imgIdx], VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                             VK_ACCESS_2_TRANSFER_READ_BIT_KHR, 0,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR);
        } else {
            cmd_img_barrier2(vk, cmd, sb->images[imgIdx], VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                             VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR, 0,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR);
        }

        vk->CmdWriteTimestamp2KHR(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT_KHR, tsPool, 1);
        if (markerBuf && vk->CmdWriteBufferMarker2AMD) {
            vk->CmdWriteBufferMarker2AMD(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT_KHR,
                                         markerBuf->buf, 4, 0x55667788u);
        }
        VK_CHECK(vk->EndCommandBuffer(cmd), "vkEndCommandBuffer(mc26)");

        uint64_t nextVal = ++(*timelineVal);
        VkSemaphoreSubmitInfoKHR waitInfo = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR,
            .semaphore = imgAvail,
            .value = 0,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR,
        };
        VkCommandBufferSubmitInfoKHR cmdInfo = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO_KHR,
            .commandBuffer = cmd,
        };
        VkSemaphoreSubmitInfoKHR sigInfos[2] = {
            {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR,
                .semaphore = renderDone,
                .value = 0,
                .stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR,
            },
            {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR,
                .semaphore = timelineSem,
                .value = nextVal,
                .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR,
            },
        };
        VkSubmitInfo2KHR si2 = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2_KHR,
            .waitSemaphoreInfoCount = 1,
            .pWaitSemaphoreInfos = &waitInfo,
            .commandBufferInfoCount = 1,
            .pCommandBufferInfos = &cmdInfo,
            .signalSemaphoreInfoCount = 2,
            .pSignalSemaphoreInfos = sigInfos,
        };
        VK_CHECK(vk->QueueSubmit2KHR(gfxQ, 1, &si2, VK_NULL_HANDLE), "vkQueueSubmit2KHR(mc26)");

        VkSemaphoreWaitInfo swi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1,
            .pSemaphores = &timelineSem,
            .pValues = &nextVal,
        };
        VK_CHECK(vk->WaitSemaphores(dev, &swi, 5000000000ull), "vkWaitSemaphores(mc26-timeline)");

        if (do_readback) {
            uint64_t ts[2] = { 0, 0 };
            VK_CHECK(vk->GetQueryPoolResults(dev, tsPool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                             VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
                     "vkGetQueryPoolResults(mc26-ts)");
            bool tsOk = (ts[1] >= ts[0] && ts[1] > 0);
            printf("MC26_TIMESTAMP2 %-10s: start=%llu end=%llu delta=%llu -> %s\n",
                   phase_name, (unsigned long long)ts[0], (unsigned long long)ts[1],
                   (unsigned long long)(ts[1] - ts[0]), tsOk ? "OK" : "BAD");
            if (!tsOk) return fail_msg("MC 26 GPU timestamp2 query returned invalid timestamps");

            if (markerBuf && markerBuf->mapped && vk->CmdWriteBufferMarker2AMD) {
                const uint32_t *mk = (const uint32_t *)markerBuf->mapped;
                bool mkOk = (mk[0] == 0x11223344u && mk[1] == 0x55667788u);
                printf("MC26_AMD_MARKER %-10s: top=0x%08x bottom=0x%08x -> %s\n",
                       phase_name, mk[0], mk[1], mkOk ? "OK" : "MISMATCH");
                if (!mkOk) return fail_msg("VK_AMD_buffer_marker did not write expected checkpoint markers");
            }

            // Y-flipped blit moves ndc_y to -ndc_y in swapchain coordinates.
            const uint8_t *px = (const uint8_t *)readbackBuf->mapped;
            bool ok = true;
            ok &= check_pixel_rgb(px, is_bgra, sb->extent.width, sb->extent.height,
                                  0.00f,  0.00f, 26, 217, 64, 10, "mc26-near-green");
            ok &= check_pixel_rgb(px, is_bgra, sb->extent.width, sb->extent.height,
                                  0.20f,  0.00f, 230, 38, 38, 10, "mc26-far-red");
            ok &= check_pixel_rgb(px, is_bgra, sb->extent.width, sb->extent.height,
                                  -0.55f, 0.50f, 38, 204, 230, 10, "mc26-bl-cyan");
            ok &= check_pixel_rgb(px, is_bgra, sb->extent.width, sb->extent.height,
                                  0.55f,  0.50f, 242, 179, 38, 10, "mc26-br-amber");
            ok &= check_pixel_rgb(px, is_bgra, sb->extent.width, sb->extent.height,
                                  -0.85f, -0.85f, 20, 32, 52, 8, "mc26-bg-clear");
            if (!ok) {
                fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: %s MC26 Y-flip blit oracle mismatch\n", phase_name);
                return 1;
            }
        }

        VkPresentInfoKHR pi = {
            .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &renderDone,
            .swapchainCount = 1,
            .pSwapchains = &sb->handle,
            .pImageIndices = &imgIdx,
        };
        VkResult pr = vk->QueuePresentKHR(presentQ, &pi);
        if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) {
            fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: %s frame %d QueuePresentKHR=%d\n",
                    phase_name, f, (int)pr);
            return 1;
        }
        pump_runloop(0.015);
    }
    printf("PHASE %-10s: %d MC26 frames presented and verified @ %ux%u\n",
           phase_name, nframes, sb->extent.width, sb->extent.height);
    return 0;
}

static bool fmt_has_color_rt(const VkFns *vk, VkPhysicalDevice phys, VkFormat fmt) {
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(phys, fmt, &fp);
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    return (fp.optimalTilingFeatures & need) == need;
}

static bool fmt_has_depth_rt(const VkFns *vk, VkPhysicalDevice phys, VkFormat fmt) {
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(phys, fmt, &fp);
    return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
}

static bool fmt_has_texel_buf(const VkFns *vk, VkPhysicalDevice phys, VkFormat fmt) {
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(phys, fmt, &fp);
    return (fp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT) != 0;
}

int main(int argc, const char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        const char *vk_lib_arg = NULL;
        bool allow_moltenvk = false;
        int frames_per_phase = 4;
        bool prefer_immediate = false;
        GarnetMcProfile profile = GARNET_MC_PROFILE_ALL;

        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--vulkan-lib") == 0 && i + 1 < argc) {
                vk_lib_arg = argv[++i];
            } else if (strcmp(argv[i], "--allow-moltenvk") == 0) {
                allow_moltenvk = true;
            } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
                frames_per_phase = atoi(argv[++i]);
                if (frames_per_phase < 1) frames_per_phase = 1;
            } else if (strcmp(argv[i], "--present-mode") == 0 && i + 1 < argc) {
                prefer_immediate = (strcmp(argv[++i], "immediate") == 0);
            } else if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
                const char *parg = argv[++i];
                if (!garnet_mc_parse_profile(parg, &profile)) {
                    fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: unknown --profile '%s' (expected all|vulkanmod|mc26-official)\n",
                            parg);
                    return 1;
                }
            }
        }

        const bool use_vm = (profile == GARNET_MC_PROFILE_ALL || profile == GARNET_MC_PROFILE_VULKANMOD);
        const bool use_mc26 = (profile == GARNET_MC_PROFILE_ALL || profile == GARNET_MC_PROFILE_MC26_OFFICIAL);

        const char *used_lib = NULL;
        void *dl = open_vulkan_loader(vk_lib_arg, &used_lib);
        if (!dl) {
            return fail_msg("unable to dlopen libvulkan.1.dylib or libvulkan_radeon.dylib (set --vulkan-lib or GARNET_VULKAN_LIB)");
        }
        printf("LOADER: %s profile=%s (VK_ICD_FILENAMES=%s, VK_DRIVER_FILES=%s)\n",
               used_lib, garnet_mc_profile_name(profile),
               getenv("VK_ICD_FILENAMES") ? getenv("VK_ICD_FILENAMES") : "<unset>",
               getenv("VK_DRIVER_FILES") ? getenv("VK_DRIVER_FILES") : "<unset>");

        VkFns vk;
        memset(&vk, 0, sizeof(vk));
        vk.GetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(dl, "vkGetInstanceProcAddr");
        if (!vk.GetInstanceProcAddr) return fail_msg("dlsym(vkGetInstanceProcAddr) failed");

        vk.EnumerateInstanceVersion = (PFN_vkEnumerateInstanceVersion)
            vk.GetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
        vk.EnumerateInstanceExtensionProperties = (PFN_vkEnumerateInstanceExtensionProperties)
            vk.GetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
        vk.CreateInstance = (PFN_vkCreateInstance)
            vk.GetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
        if (!vk.EnumerateInstanceExtensionProperties || !vk.CreateInstance) {
            return fail_msg("missing global Vulkan instance entrypoints");
        }

        uint32_t instVer = VK_API_VERSION_1_0;
        if (vk.EnumerateInstanceVersion) vk.EnumerateInstanceVersion(&instVer);
        printf("INSTANCE_VERSION: %u.%u.%u\n",
               VK_API_VERSION_MAJOR(instVer), VK_API_VERSION_MINOR(instVer), VK_API_VERSION_PATCH(instVer));
        if (instVer < VK_API_VERSION_1_2) {
            return fail_msg("Minecraft Vulkan requires instance version >= 1.2");
        }

        uint32_t iextCount = 0;
        VK_CHECK(vk.EnumerateInstanceExtensionProperties(NULL, &iextCount, NULL), "EnumerateInstanceExt(count)");
        VkExtensionProperties *iexts = calloc(iextCount ? iextCount : 1, sizeof(VkExtensionProperties));
        if (!iexts) return fail_msg("OOM");
        VK_CHECK(vk.EnumerateInstanceExtensionProperties(NULL, &iextCount, iexts), "EnumerateInstanceExt");

        bool hasSurface = has_ext(iexts, iextCount, VK_KHR_SURFACE_EXTENSION_NAME);
        bool hasMetalSurface = has_ext(iexts, iextCount, GARNET_VK_EXT_METAL_SURFACE_NAME);
        bool hasMvkSurface = has_ext(iexts, iextCount, "VK_MVK_macos_surface");
        bool hasPortability = has_ext(iexts, iextCount, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        bool hasDebugUtils = has_ext(iexts, iextCount, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        printf("INSTANCE_EXTS: count=%u VK_KHR_surface=%d VK_EXT_metal_surface=%d VK_MVK_macos_surface=%d portability=%d debug_utils=%d\n",
               iextCount, hasSurface, hasMetalSurface, hasMvkSurface, hasPortability, hasDebugUtils);
        free(iexts);
        if (!hasSurface || !hasMetalSurface) {
            return fail_msg("required VK_KHR_surface or VK_EXT_metal_surface not advertised");
        }

        const char *reqInstExts[3];
        uint32_t reqInstExtCount = 0;
        reqInstExts[reqInstExtCount++] = VK_KHR_SURFACE_EXTENSION_NAME;
        reqInstExts[reqInstExtCount++] = GARNET_VK_EXT_METAL_SURFACE_NAME;
        VkInstanceCreateFlags instFlags = 0;
        // Official MC 26 VulkanInstance enables portability enumeration on macOS when advertised.
        if (use_mc26 && hasPortability) {
            reqInstExts[reqInstExtCount++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
            instFlags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        }
        VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "GarnetVulkanMinecraftPrep",
            .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
            .pEngineName = use_mc26 ? "RenderPearlPrep" : "VulkanModPrep",
            .engineVersion = VK_MAKE_VERSION(26, 3, 0),
            .apiVersion = VK_API_VERSION_1_2,
        };
        VkInstanceCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .flags = instFlags,
            .pApplicationInfo = &appInfo,
            .enabledExtensionCount = reqInstExtCount,
            .ppEnabledExtensionNames = reqInstExts,
        };
        VkInstance instance = VK_NULL_HANDLE;
        VK_CHECK(vk.CreateInstance(&ici, NULL, &instance), "vkCreateInstance");

        LOAD_INST_FN(&vk, instance, DestroyInstance);
        LOAD_INST_FN(&vk, instance, EnumeratePhysicalDevices);
        LOAD_INST_FN(&vk, instance, GetPhysicalDeviceProperties);
        LOAD_INST_FN(&vk, instance, GetPhysicalDeviceProperties2);
        LOAD_INST_FN(&vk, instance, GetPhysicalDeviceFeatures2);
        LOAD_INST_FN(&vk, instance, GetPhysicalDeviceQueueFamilyProperties);
        LOAD_INST_FN(&vk, instance, EnumerateDeviceExtensionProperties);
        LOAD_INST_FN(&vk, instance, GetPhysicalDeviceFormatProperties);
        LOAD_INST_FN(&vk, instance, GetPhysicalDeviceMemoryProperties);
        LOAD_INST_FN(&vk, instance, CreateDevice);
        LOAD_INST_FN(&vk, instance, DestroyDevice);
        LOAD_INST_FN(&vk, instance, GetDeviceProcAddr);
        LOAD_INST_FN(&vk, instance, GetPhysicalDeviceSurfaceSupportKHR);
        LOAD_INST_FN(&vk, instance, GetPhysicalDeviceSurfaceCapabilitiesKHR);
        LOAD_INST_FN(&vk, instance, GetPhysicalDeviceSurfaceFormatsKHR);
        LOAD_INST_FN(&vk, instance, GetPhysicalDeviceSurfacePresentModesKHR);
        LOAD_INST_FN(&vk, instance, DestroySurfaceKHR);
        vk.CreateMetalSurfaceEXT = (PFN_GarnetCreateMetalSurfaceEXT)
            vk.GetInstanceProcAddr(instance, "vkCreateMetalSurfaceEXT");
        if (!vk.CreateMetalSurfaceEXT) return fail_msg("missing vkCreateMetalSurfaceEXT");

        // Create NSWindow + CAMetalLayer (matching GLFW / SDL3 Cocoa surface creation).
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        [NSApp finishLaunching];

        const uint32_t initW = 640, initH = 360;
        NSWindow *window = [[NSWindow alloc]
            initWithContentRect:NSMakeRect(120, 120, initW, initH)
                      styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        [window setReleasedWhenClosed:NO];
        [window setTitle:@"Garnet Vulkan Minecraft Prep"];
        NSView *content = [window contentView];
        CAMetalLayer *metalLayer = [CAMetalLayer layer];
        metalLayer.contentsScale = 1.0;
        metalLayer.drawableSize = CGSizeMake(initW, initH);
        [content setWantsLayer:YES];
        [content setLayer:metalLayer];
        [window makeKeyAndOrderFront:nil];
        pump_runloop(0.08);

        GarnetMetalSurfaceCreateInfoEXT msci = {
            .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
            .pNext = NULL,
            .flags = 0,
            .pLayer = (__bridge const void *)metalLayer,
        };
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        VK_CHECK(vk.CreateMetalSurfaceEXT(instance, &msci, NULL, &surface), "vkCreateMetalSurfaceEXT");

        uint32_t pdCount = 0;
        VK_CHECK(vk.EnumeratePhysicalDevices(instance, &pdCount, NULL), "EnumeratePhysicalDevices(count)");
        if (pdCount == 0) return fail_msg("0 Vulkan physical devices found");
        VkPhysicalDevice *pds = calloc(pdCount, sizeof(VkPhysicalDevice));
        if (!pds) return fail_msg("OOM");
        VK_CHECK(vk.EnumeratePhysicalDevices(instance, &pdCount, pds), "EnumeratePhysicalDevices");

        VkPhysicalDevice phys = VK_NULL_HANDLE;
        VkPhysicalDeviceProperties props;
        memset(&props, 0, sizeof(props));
        for (uint32_t i = 0; i < pdCount; i++) {
            VkPhysicalDeviceProperties p;
            vk.GetPhysicalDeviceProperties(pds[i], &p);
            printf("GPU[%u]: %s (vendor=0x%04x device=0x%04x type=%d api=%u.%u.%u)\n",
                   i, p.deviceName, p.vendorID, p.deviceID, (int)p.deviceType,
                   VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion),
                   VK_API_VERSION_PATCH(p.apiVersion));
            bool isMvk = contains_ci(p.deviceName, "moltenvk");
            if (!phys || (!isMvk && p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)) {
                phys = pds[i];
                props = p;
            }
        }
        free(pds);

        if (!allow_moltenvk && contains_ci(props.deviceName, "moltenvk")) {
            return fail_msg("selected device is MoltenVK; ensure VK_ICD_FILENAMES and VK_DRIVER_FILES point exclusively to Garnet radeon ICD and libvulkan.1.dylib is loaded");
        }
        if (props.apiVersion < VK_API_VERSION_1_2) {
            return fail_msg("physical device apiVersion < 1.2");
        }

        // Audit required + optional device extensions across both VulkanMod and MC 26.x official.
        uint32_t dextCount = 0;
        VK_CHECK(vk.EnumerateDeviceExtensionProperties(phys, NULL, &dextCount, NULL), "EnumerateDeviceExt(count)");
        VkExtensionProperties *dexts = calloc(dextCount ? dextCount : 1, sizeof(VkExtensionProperties));
        if (!dexts) return fail_msg("OOM");
        VK_CHECK(vk.EnumerateDeviceExtensionProperties(phys, NULL, &dextCount, dexts), "EnumerateDeviceExt");
        bool hasSwapchain = has_ext(dexts, dextCount, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        bool hasDynRender = has_ext(dexts, dextCount, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
        bool hasSync2 = has_ext(dexts, dextCount, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
        bool hasPushDesc = has_ext(dexts, dextCount, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
        bool hasVdiv = has_ext(dexts, dextCount, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
        bool hasMultiDraw = has_ext(dexts, dextCount, VK_EXT_MULTI_DRAW_EXTENSION_NAME);
        bool hasAmdMarker = has_ext(dexts, dextCount, VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
        bool hasCalTs = has_ext(dexts, dextCount, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
        bool hasPortSubset = has_ext(dexts, dextCount, "VK_KHR_portability_subset");
        bool hasDescIndexing = has_ext(dexts, dextCount, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
        bool hasEds1 = has_ext(dexts, dextCount, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
        bool hasEds2 = has_ext(dexts, dextCount, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME);
        bool hasVids = has_ext(dexts, dextCount, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
        free(dexts);

        printf("DEVICE_EXTS: count=%u swapchain=%d dynamic_rendering=%d sync2=%d push_descriptor=%d vertex_divisor=%d\n",
               dextCount, hasSwapchain, hasDynRender, hasSync2, hasPushDesc, hasVdiv);
        printf("MC26_OPT_EXTS: multi_draw=%d amd_marker=%d calibrated_ts=%d portability_subset=%d desc_idx=%d eds1=%d eds2=%d vids=%d\n",
               hasMultiDraw, hasAmdMarker, hasCalTs, hasPortSubset, hasDescIndexing, hasEds1, hasEds2, hasVids);

        // Query driver ID + limits via Properties2 chain.
        VkPhysicalDeviceDriverProperties drvProps = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
        };
        VkPhysicalDeviceVulkan11Properties p11 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES,
            .pNext = &drvProps,
        };
        VkPhysicalDevicePushDescriptorPropertiesKHR pushDescProps = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR,
        };
        VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT vdivProps = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT,
        };
        VkPhysicalDeviceMultiDrawPropertiesEXT mdProps = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTI_DRAW_PROPERTIES_EXT,
        };
        void *propHead = &p11;
        if (hasPushDesc) { pushDescProps.pNext = propHead; propHead = &pushDescProps; }
        if (hasVdiv)     { vdivProps.pNext = propHead; propHead = &vdivProps; }
        if (hasMultiDraw){ mdProps.pNext = propHead; propHead = &mdProps; }
        VkPhysicalDeviceProperties2 p2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = propHead,
        };
        vk.GetPhysicalDeviceProperties2(phys, &p2);
        printf("DRIVER: id=%u name=\"%s\" info=\"%s\" problematic=%d\n",
               (unsigned)drvProps.driverID, drvProps.driverName, drvProps.driverInfo,
               garnet_mc26_is_known_problematic_device((uint32_t)drvProps.driverID, props.vendorID, props.deviceID));
        printf("LIMITS: maxImg2D=%u maxAniso=%.1f minUBOAlign=%llu maxColorAtt=%u maxDrawIndirect=%u maxPushConst=%u maxPushDesc=%u maxVDiv=%u maxMultiDraw=%u maxAlloc=%llu tsPeriod=%.3f\n",
               props.limits.maxImageDimension2D, props.limits.maxSamplerAnisotropy,
               (unsigned long long)props.limits.minUniformBufferOffsetAlignment,
               props.limits.maxColorAttachments, props.limits.maxDrawIndirectCount,
               props.limits.maxPushConstantsSize, pushDescProps.maxPushDescriptors,
               vdivProps.maxVertexAttribDivisor, mdProps.maxMultiDrawCount,
               (unsigned long long)p11.maxMemoryAllocationSize, props.limits.timestampPeriod);

        // Audit required + optional features via Features2 chain.
        VkPhysicalDeviceSynchronization2FeaturesKHR s2f = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR,
        };
        VkPhysicalDeviceDynamicRenderingFeaturesKHR drf = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR,
            .pNext = &s2f,
        };
        VkPhysicalDeviceVulkan12Features f12 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
            .pNext = &drf,
        };
        VkPhysicalDeviceVulkan11Features f11 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
            .pNext = &f12,
        };
        VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT vdivFeat = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
        };
        VkPhysicalDeviceMultiDrawFeaturesEXT mdFeat = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTI_DRAW_FEATURES_EXT,
        };
        void *featHead = &f11;
        if (hasVdiv)     { vdivFeat.pNext = featHead; featHead = &vdivFeat; }
        if (hasMultiDraw){ mdFeat.pNext = featHead; featHead = &mdFeat; }
        VkPhysicalDeviceFeatures2 f2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            .pNext = featHead,
        };
        vk.GetPhysicalDeviceFeatures2(phys, &f2);
        printf("FEATURES: aniso=%u logicOp=%u mdi=%u difi=%u wideLines=%u fillNonSolid=%u indBlend=%u depthClamp=%u drawParams=%u timelineSem=%u hostQueryReset=%u filterMinmax=%u descIdx=%u bda=%u dynRender=%u sync2=%u vdiv=%u vdiv0=%u multiDraw=%u\n",
               f2.features.samplerAnisotropy, f2.features.logicOp,
               f2.features.multiDrawIndirect, f2.features.drawIndirectFirstInstance,
               f2.features.wideLines, f2.features.fillModeNonSolid,
               f2.features.independentBlend, f2.features.depthClamp,
               f11.shaderDrawParameters, f12.timelineSemaphore, f12.hostQueryReset,
               f12.samplerFilterMinmax, f12.descriptorIndexing, f12.bufferDeviceAddress,
               drf.dynamicRendering, s2f.synchronization2,
               vdivFeat.vertexAttributeInstanceRateDivisor,
               vdivFeat.vertexAttributeInstanceRateZeroDivisor,
               mdFeat.multiDraw);

        // Queue discovery matching VulkanMod roles and MC 26 combined GRAPHICS|COMPUTE|PRESENT requirement.
        uint32_t qfCount = 0;
        vk.GetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, NULL);
        VkQueueFamilyProperties *qfs = calloc(qfCount ? qfCount : 1, sizeof(VkQueueFamilyProperties));
        if (!qfs) return fail_msg("OOM");
        vk.GetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, qfs);
        uint32_t gfxFam = UINT32_MAX, presFam = UINT32_MAX, compFam = UINT32_MAX, xferFam = UINT32_MAX;
        uint32_t combinedFam = UINT32_MAX;
        for (uint32_t i = 0; i < qfCount; i++) {
            VkBool32 sup = VK_FALSE;
            vk.GetPhysicalDeviceSurfaceSupportKHR(phys, i, surface, &sup);
            VkQueueFlags fl = qfs[i].queueFlags;
            if ((fl & VK_QUEUE_GRAPHICS_BIT) && gfxFam == UINT32_MAX) gfxFam = i;
            if (sup && (presFam == UINT32_MAX || i == gfxFam)) presFam = i;
            if (((fl & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                 (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) &&
                sup && combinedFam == UINT32_MAX) {
                combinedFam = i;
            }
            if ((fl & VK_QUEUE_COMPUTE_BIT) && !(fl & VK_QUEUE_GRAPHICS_BIT) && compFam == UINT32_MAX) compFam = i;
            if ((fl & VK_QUEUE_TRANSFER_BIT) && !(fl & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) && xferFam == UINT32_MAX) xferFam = i;
        }
        if (combinedFam != UINT32_MAX) {
            gfxFam = combinedFam;
            presFam = combinedFam;
        }
        if (compFam == UINT32_MAX) compFam = gfxFam;
        if (xferFam == UINT32_MAX) xferFam = compFam;
        free(qfs);
        printf("QUEUES: families=%u gfx=%u present=%u compute=%u transfer=%u combined_gcp=%d\n",
               qfCount, gfxFam, presFam, compFam, xferFam, combinedFam != UINT32_MAX);

        // Probe MainTarget, OIT, Vibrant Visuals HDR, texel buffer, and depth/stencil formats.
        bool fmtRgba8 = fmt_has_color_rt(&vk, phys, VK_FORMAT_R8G8B8A8_UNORM);
        bool fmtBgra8 = fmt_has_color_rt(&vk, phys, VK_FORMAT_B8G8R8A8_UNORM);
        bool fmtBgra8Srgb = fmt_has_color_rt(&vk, phys, VK_FORMAT_B8G8R8A8_SRGB);
        bool fmtRgba16f = fmt_has_color_rt(&vk, phys, VK_FORMAT_R16G16B16A16_SFLOAT);
        bool fmtR11g11b10f = fmt_has_color_rt(&vk, phys, VK_FORMAT_B10G11R11_UFLOAT_PACK32);
        bool fmtRgb10a2 = fmt_has_color_rt(&vk, phys, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
        bool fmtR16f = fmt_has_color_rt(&vk, phys, VK_FORMAT_R16_SFLOAT);
        bool fmtRg16f = fmt_has_color_rt(&vk, phys, VK_FORMAT_R16G16_SFLOAT);
        bool fmtR32f = fmt_has_color_rt(&vk, phys, VK_FORMAT_R32_SFLOAT);
        bool fmtR8 = fmt_has_color_rt(&vk, phys, VK_FORMAT_R8_UNORM);
        bool fmtRg8 = fmt_has_color_rt(&vk, phys, VK_FORMAT_R8G8_UNORM);
        bool fmtR32SintTex = fmt_has_texel_buf(&vk, phys, VK_FORMAT_R32_SINT);
        bool fmtD32 = fmt_has_depth_rt(&vk, phys, VK_FORMAT_D32_SFLOAT);
        bool fmtD32S8 = fmt_has_depth_rt(&vk, phys, VK_FORMAT_D32_SFLOAT_S8_UINT);
        bool fmtD16 = fmt_has_depth_rt(&vk, phys, VK_FORMAT_D16_UNORM);
        bool fmtS8 = fmt_has_depth_rt(&vk, phys, VK_FORMAT_S8_UINT);
        bool fmtD24S8 = fmt_has_depth_rt(&vk, phys, VK_FORMAT_D24_UNORM_S8_UINT);
        printf("FORMATS: rgba8=%d bgra8=%d bgra8_srgb=%d rgba16f=%d r11g11b10f=%d rgb10a2=%d r16f=%d rg16f=%d r32f=%d r8=%d rg8=%d r32i_tex=%d d32=%d d32s8=%d d16=%d s8=%d d24s8=%d\n",
               fmtRgba8, fmtBgra8, fmtBgra8Srgb, fmtRgba16f, fmtR11g11b10f, fmtRgb10a2,
               fmtR16f, fmtRg16f, fmtR32f, fmtR8, fmtRg8, fmtR32SintTex,
               fmtD32, fmtD32S8, fmtD16, fmtS8, fmtD24S8);

        // Depth format selection matching VulkanMod priority order (for VulkanMod phase).
        const VkFormat depthCandidates[4] = {
            VK_FORMAT_D24_UNORM_S8_UINT,
            VK_FORMAT_X8_D24_UNORM_PACK32,
            VK_FORMAT_D32_SFLOAT,
            VK_FORMAT_D32_SFLOAT_S8_UINT,
        };
        VkFormat depthFmt = VK_FORMAT_UNDEFINED;
        VkImageAspectFlags depthAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        for (int i = 0; i < 4; i++) {
            if (fmt_has_depth_rt(&vk, phys, depthCandidates[i])) {
                depthFmt = depthCandidates[i];
                if (depthFmt == VK_FORMAT_D24_UNORM_S8_UINT || depthFmt == VK_FORMAT_D32_SFLOAT_S8_UINT) {
                    depthAspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
                }
                break;
            }
        }

        // Surface capabilities, formats & present modes.
        VkSurfaceCapabilitiesKHR scaps;
        VK_CHECK(vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &scaps), "SurfaceCapabilities");

        uint32_t sfCount = 0;
        VK_CHECK(vk.GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &sfCount, NULL), "SurfaceFormats(count)");
        if (sfCount == 0) return fail_msg("0 surface formats");
        VkSurfaceFormatKHR *sfs = calloc(sfCount, sizeof(VkSurfaceFormatKHR));
        if (!sfs) return fail_msg("OOM");
        VK_CHECK(vk.GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &sfCount, sfs), "SurfaceFormats");
        VkSurfaceFormatKHR chosenFmt = sfs[0];
        bool surfHasUnormSrgbNl = false, surfHasBgra8Srgb = false, surfHasRgba16f = false;
        for (uint32_t i = 0; i < sfCount; i++) {
            if ((sfs[i].format == VK_FORMAT_B8G8R8A8_UNORM || sfs[i].format == VK_FORMAT_R8G8B8A8_UNORM) &&
                sfs[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                if (!surfHasUnormSrgbNl) chosenFmt = sfs[i];
                surfHasUnormSrgbNl = true;
            }
            if (sfs[i].format == VK_FORMAT_B8G8R8A8_SRGB &&
                sfs[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                surfHasBgra8Srgb = true;
            }
            if (sfs[i].format == VK_FORMAT_R16G16B16A16_SFLOAT) {
                surfHasRgba16f = true;
            }
        }
        free(sfs);

        uint32_t pmCount = 0;
        VK_CHECK(vk.GetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pmCount, NULL), "PresentModes(count)");
        VkPresentModeKHR *pms = calloc(pmCount ? pmCount : 1, sizeof(VkPresentModeKHR));
        if (!pms) return fail_msg("OOM");
        if (pmCount > 0) {
            VK_CHECK(vk.GetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pmCount, pms), "PresentModes");
        }
        bool hasFifo = false, hasImm = false, hasMailbox = false, hasFifoRelaxed = false;
        VkPresentModeKHR chosenMode = VK_PRESENT_MODE_FIFO_KHR;
        for (uint32_t i = 0; i < pmCount; i++) {
            if (pms[i] == VK_PRESENT_MODE_FIFO_KHR) hasFifo = true;
            if (pms[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) hasImm = true;
            if (pms[i] == VK_PRESENT_MODE_MAILBOX_KHR) hasMailbox = true;
            if (pms[i] == VK_PRESENT_MODE_FIFO_RELAXED_KHR) hasFifoRelaxed = true;
        }
        if (prefer_immediate && hasImm) chosenMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        else if (hasFifo) chosenMode = VK_PRESENT_MODE_FIFO_KHR;
        else if (pmCount > 0) chosenMode = pms[0];
        printf("SURFACE: formats=%u chosenFmt=%d colorSpace=%d bgra8_srgb=%d rgba16f=%d imgs=%u..%u usage=0x%x alpha=0x%x presentModes=%u fifo=%d immediate=%d mailbox=%d fifo_relaxed=%d chosenMode=%d\n",
               sfCount, (int)chosenFmt.format, (int)chosenFmt.colorSpace,
               surfHasBgra8Srgb, surfHasRgba16f,
               scaps.minImageCount, scaps.maxImageCount,
               scaps.supportedUsageFlags, scaps.supportedCompositeAlpha,
               pmCount, hasFifo, hasImm, hasMailbox, hasFifoRelaxed, (int)chosenMode);
        free(pms);

        // Unified readiness evaluation for BOTH VulkanMod and Official Minecraft 26.x.
        GarnetMcVkCaps auditCaps;
        memset(&auditCaps, 0, sizeof(auditCaps));
        auditCaps.instance_api_version = instVer;
        auditCaps.device_api_version = props.apiVersion;
        auditCaps.vendor_id = props.vendorID;
        auditCaps.device_id = props.deviceID;
        auditCaps.driver_id = (uint32_t)drvProps.driverID;
        auditCaps.is_discrete = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
        auditCaps.inst_surface = hasSurface;
        auditCaps.inst_metal_surface = hasMetalSurface;
        auditCaps.inst_portability_enum = hasPortability;
        auditCaps.inst_debug_utils = hasDebugUtils;
        auditCaps.ext_swapchain = hasSwapchain;
        auditCaps.ext_dynamic_rendering = hasDynRender;
        auditCaps.ext_synchronization2 = hasSync2;
        auditCaps.ext_push_descriptor = hasPushDesc;
        auditCaps.ext_vertex_attribute_divisor = hasVdiv;
        auditCaps.ext_multi_draw = hasMultiDraw;
        auditCaps.ext_amd_buffer_marker = hasAmdMarker;
        auditCaps.ext_calibrated_timestamps = hasCalTs;
        auditCaps.ext_portability_subset = hasPortSubset;
        auditCaps.ext_descriptor_indexing = hasDescIndexing;
        auditCaps.ext_extended_dynamic_state = hasEds1;
        auditCaps.ext_extended_dynamic_state2 = hasEds2;
        auditCaps.ext_vertex_input_dynamic_state = hasVids;
        auditCaps.feat_sampler_anisotropy = (f2.features.samplerAnisotropy != 0);
        auditCaps.feat_logic_op = (f2.features.logicOp != 0);
        auditCaps.feat_multi_draw_indirect = (f2.features.multiDrawIndirect != 0);
        auditCaps.feat_draw_indirect_first_instance = (f2.features.drawIndirectFirstInstance != 0);
        auditCaps.feat_wide_lines = (f2.features.wideLines != 0);
        auditCaps.feat_fill_mode_non_solid = (f2.features.fillModeNonSolid != 0);
        auditCaps.feat_independent_blend = (f2.features.independentBlend != 0);
        auditCaps.feat_depth_clamp = (f2.features.depthClamp != 0);
        auditCaps.feat_shader_draw_parameters = (f11.shaderDrawParameters != 0);
        auditCaps.feat_timeline_semaphore = (f12.timelineSemaphore != 0);
        auditCaps.feat_host_query_reset = (f12.hostQueryReset != 0);
        auditCaps.feat_sampler_filter_minmax = (f12.samplerFilterMinmax != 0);
        auditCaps.feat_descriptor_indexing = (f12.descriptorIndexing != 0);
        auditCaps.feat_buffer_device_address = (f12.bufferDeviceAddress != 0);
        auditCaps.feat_dynamic_rendering = (drf.dynamicRendering != 0);
        auditCaps.feat_synchronization2 = (s2f.synchronization2 != 0);
        auditCaps.feat_vertex_attrib_divisor = (vdivFeat.vertexAttributeInstanceRateDivisor != 0);
        auditCaps.feat_vertex_attrib_zero_divisor = (vdivFeat.vertexAttributeInstanceRateZeroDivisor != 0);
        auditCaps.feat_multi_draw = (mdFeat.multiDraw != 0);
        auditCaps.has_gfx_queue = (gfxFam != UINT32_MAX);
        auditCaps.has_present_queue = (presFam != UINT32_MAX);
        auditCaps.has_combined_gfx_compute_present = (combinedFam != UINT32_MAX);
        auditCaps.surf_has_bgra8_or_rgba8_unorm_srgb_nl = surfHasUnormSrgbNl;
        auditCaps.surf_has_bgra8_srgb = surfHasBgra8Srgb;
        auditCaps.surf_has_rgba16f = surfHasRgba16f;
        auditCaps.surf_usage_color_attachment = ((scaps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0);
        auditCaps.surf_usage_sampled = ((scaps.supportedUsageFlags & VK_IMAGE_USAGE_SAMPLED_BIT) != 0);
        auditCaps.surf_usage_transfer_dst = ((scaps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0);
        auditCaps.surf_usage_transfer_src = ((scaps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0);
        auditCaps.surf_composite_opaque = ((scaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) != 0);
        auditCaps.surf_min_image_count = scaps.minImageCount;
        auditCaps.surf_max_image_count = scaps.maxImageCount;
        auditCaps.surf_present_fifo = hasFifo;
        auditCaps.surf_present_immediate = hasImm;
        auditCaps.surf_present_mailbox = hasMailbox;
        auditCaps.surf_present_fifo_relaxed = hasFifoRelaxed;
        auditCaps.fmt_rgba8_unorm_rt = fmtRgba8;
        auditCaps.fmt_bgra8_unorm_rt = fmtBgra8;
        auditCaps.fmt_bgra8_srgb_rt = fmtBgra8Srgb;
        auditCaps.fmt_rgba16f_rt = fmtRgba16f;
        auditCaps.fmt_r11g11b10f_rt = fmtR11g11b10f;
        auditCaps.fmt_rgb10a2_unorm_rt = fmtRgb10a2;
        auditCaps.fmt_r16f_rt = fmtR16f;
        auditCaps.fmt_rg16f_rt = fmtRg16f;
        auditCaps.fmt_r32f_rt = fmtR32f;
        auditCaps.fmt_r8_unorm_rt = fmtR8;
        auditCaps.fmt_rg8_unorm_rt = fmtRg8;
        auditCaps.fmt_r32_sint_texel = fmtR32SintTex;
        auditCaps.fmt_d32_sfloat = fmtD32;
        auditCaps.fmt_d32_sfloat_s8_uint = fmtD32S8;
        auditCaps.fmt_d16_unorm = fmtD16;
        auditCaps.fmt_s8_uint = fmtS8;
        auditCaps.fmt_d24_unorm_s8_uint = fmtD24S8;
        auditCaps.max_image_dim_2d = props.limits.maxImageDimension2D;
        auditCaps.max_sampler_anisotropy = props.limits.maxSamplerAnisotropy;
        auditCaps.min_ubo_offset_alignment = props.limits.minUniformBufferOffsetAlignment;
        auditCaps.max_color_attachments = props.limits.maxColorAttachments;
        auditCaps.max_draw_indirect_count = props.limits.maxDrawIndirectCount;
        auditCaps.max_push_constants_size = props.limits.maxPushConstantsSize;
        auditCaps.max_push_descriptors = pushDescProps.maxPushDescriptors;
        auditCaps.max_vertex_attrib_divisor = vdivProps.maxVertexAttribDivisor;
        auditCaps.max_multi_draw_count = mdProps.maxMultiDrawCount;
        auditCaps.max_memory_allocation_size = p11.maxMemoryAllocationSize;
        auditCaps.timestamp_period = props.limits.timestampPeriod;

        char vmMissing[512];
        char mc26Missing[512];
        bool vmReady = garnet_mc_eval_vulkanmod(&auditCaps, vmMissing, sizeof(vmMissing));
        bool mc26Ready = garnet_mc_eval_mc26_official(&auditCaps, mc26Missing, sizeof(mc26Missing));
        printf("VULKANMOD_READY: %s%s%s%s\n", vmReady ? "YES" : "NO",
               vmReady ? "" : " missing=[", vmReady ? "" : vmMissing,
               vmReady ? "" : "]");
        printf("MC26_OFFICIAL_VULKAN_READY: %s%s%s%s\n", mc26Ready ? "YES" : "NO",
               mc26Ready ? "" : " missing=[", mc26Ready ? "" : mc26Missing,
               mc26Ready ? "" : "]");

        if (use_vm && !vmReady) {
            fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: VulkanMod readiness check failed: %s\n", vmMissing);
            return 1;
        }
        if (use_mc26 && !mc26Ready) {
            fprintf(stderr, "VULKAN_MINECRAFT_PREP_FAIL: MC 26 official Vulkan readiness check failed: %s\n", mc26Missing);
            return 1;
        }
        if (depthFmt == VK_FORMAT_UNDEFINED) depthFmt = VK_FORMAT_D32_SFLOAT;

        // Create logical device enabling required & optional extensions/features for active profile(s).
        float qPrio = 1.0f;
        VkDeviceQueueCreateInfo qcis[2];
        uint32_t qciCount = 0;
        qcis[qciCount++] = (VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = gfxFam,
            .queueCount = 1,
            .pQueuePriorities = &qPrio,
        };
        if (presFam != gfxFam) {
            qcis[qciCount++] = (VkDeviceQueueCreateInfo){
                .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                .queueFamilyIndex = presFam,
                .queueCount = 1,
                .pQueuePriorities = &qPrio,
            };
        }
        const char *reqDevExts[8];
        uint32_t reqDevExtCount = 0;
        reqDevExts[reqDevExtCount++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
        reqDevExts[reqDevExtCount++] = VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME;
        reqDevExts[reqDevExtCount++] = VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME;
        bool enableMultiDraw = false;
        bool enableAmdMarker = false;
        bool enableCalTs = false;
        if (use_mc26) {
            reqDevExts[reqDevExtCount++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
            reqDevExts[reqDevExtCount++] = VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
            if (hasMultiDraw && mdFeat.multiDraw) {
                reqDevExts[reqDevExtCount++] = VK_EXT_MULTI_DRAW_EXTENSION_NAME;
                enableMultiDraw = true;
            }
            if (hasAmdMarker) {
                reqDevExts[reqDevExtCount++] = VK_AMD_BUFFER_MARKER_EXTENSION_NAME;
                enableAmdMarker = true;
            }
            if (hasCalTs) {
                reqDevExts[reqDevExtCount++] = VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
                enableCalTs = true;
            }
        }

        VkPhysicalDeviceSynchronization2FeaturesKHR enS2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR,
            .synchronization2 = VK_TRUE,
        };
        VkPhysicalDeviceDynamicRenderingFeaturesKHR enDr = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR,
            .pNext = &enS2,
            .dynamicRendering = VK_TRUE,
        };
        VkPhysicalDeviceVulkan12Features en12 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
            .pNext = &enDr,
            .hostQueryReset = VK_TRUE,
            .samplerFilterMinmax = (use_vm || f12.samplerFilterMinmax) ? VK_TRUE : VK_FALSE,
            .timelineSemaphore = (use_mc26 || f12.timelineSemaphore) ? VK_TRUE : VK_FALSE,
        };
        VkPhysicalDeviceVulkan11Features en11 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
            .pNext = &en12,
            .shaderDrawParameters = VK_TRUE,
        };
        VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT enVdiv = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
            .vertexAttributeInstanceRateDivisor = VK_TRUE,
        };
        VkPhysicalDeviceMultiDrawFeaturesEXT enMd = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTI_DRAW_FEATURES_EXT,
            .multiDraw = VK_TRUE,
        };
        void *devNext = &en11;
        if (use_mc26) {
            enVdiv.pNext = devNext;
            devNext = &enVdiv;
        }
        if (enableMultiDraw) {
            enMd.pNext = devNext;
            devNext = &enMd;
        }
        VkPhysicalDeviceFeatures enCore = {
            .samplerAnisotropy = VK_TRUE,
            .logicOp = (use_vm || f2.features.logicOp) ? VK_TRUE : VK_FALSE,
            .multiDrawIndirect = VK_TRUE,
            .drawIndirectFirstInstance = (use_mc26 || f2.features.drawIndirectFirstInstance) ? VK_TRUE : VK_FALSE,
            .wideLines = (use_vm || f2.features.wideLines) ? VK_TRUE : VK_FALSE,
            .fillModeNonSolid = f2.features.fillModeNonSolid ? VK_TRUE : VK_FALSE,
        };
        VkDeviceCreateInfo dci = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .pNext = devNext,
            .queueCreateInfoCount = qciCount,
            .pQueueCreateInfos = qcis,
            .enabledExtensionCount = reqDevExtCount,
            .ppEnabledExtensionNames = reqDevExts,
            .pEnabledFeatures = &enCore,
        };
        VkDevice dev = VK_NULL_HANDLE;
        VK_CHECK(vk.CreateDevice(phys, &dci, NULL, &dev), "vkCreateDevice");

        LOAD_DEV_FN(&vk, dev, GetDeviceQueue);
        LOAD_DEV_FN(&vk, dev, CreateSwapchainKHR);
        LOAD_DEV_FN(&vk, dev, DestroySwapchainKHR);
        LOAD_DEV_FN(&vk, dev, GetSwapchainImagesKHR);
        LOAD_DEV_FN(&vk, dev, AcquireNextImageKHR);
        LOAD_DEV_FN(&vk, dev, QueuePresentKHR);
        LOAD_DEV_FN(&vk, dev, CreateImage);
        LOAD_DEV_FN(&vk, dev, DestroyImage);
        LOAD_DEV_FN(&vk, dev, GetImageMemoryRequirements);
        LOAD_DEV_FN(&vk, dev, BindImageMemory);
        LOAD_DEV_FN(&vk, dev, CreateImageView);
        LOAD_DEV_FN(&vk, dev, DestroyImageView);
        LOAD_DEV_FN(&vk, dev, CreateBuffer);
        LOAD_DEV_FN(&vk, dev, DestroyBuffer);
        LOAD_DEV_FN(&vk, dev, GetBufferMemoryRequirements);
        LOAD_DEV_FN(&vk, dev, BindBufferMemory);
        LOAD_DEV_FN(&vk, dev, AllocateMemory);
        LOAD_DEV_FN(&vk, dev, FreeMemory);
        LOAD_DEV_FN(&vk, dev, MapMemory);
        LOAD_DEV_FN(&vk, dev, UnmapMemory);
        LOAD_DEV_FN(&vk, dev, CreateShaderModule);
        LOAD_DEV_FN(&vk, dev, DestroyShaderModule);
        LOAD_DEV_FN(&vk, dev, CreateDescriptorSetLayout);
        LOAD_DEV_FN(&vk, dev, DestroyDescriptorSetLayout);
        LOAD_DEV_FN(&vk, dev, CreateDescriptorPool);
        LOAD_DEV_FN(&vk, dev, DestroyDescriptorPool);
        LOAD_DEV_FN(&vk, dev, AllocateDescriptorSets);
        LOAD_DEV_FN(&vk, dev, UpdateDescriptorSets);
        LOAD_DEV_FN(&vk, dev, CreatePipelineLayout);
        LOAD_DEV_FN(&vk, dev, DestroyPipelineLayout);
        LOAD_DEV_FN(&vk, dev, CreateGraphicsPipelines);
        LOAD_DEV_FN(&vk, dev, DestroyPipeline);
        LOAD_DEV_FN(&vk, dev, CreateCommandPool);
        LOAD_DEV_FN(&vk, dev, DestroyCommandPool);
        LOAD_DEV_FN(&vk, dev, AllocateCommandBuffers);
        LOAD_DEV_FN(&vk, dev, ResetCommandBuffer);
        LOAD_DEV_FN(&vk, dev, BeginCommandBuffer);
        LOAD_DEV_FN(&vk, dev, EndCommandBuffer);
        LOAD_DEV_FN(&vk, dev, CmdPipelineBarrier);
        LOAD_DEV_FN(&vk, dev, CmdPipelineBarrier2KHR);
        LOAD_DEV_FN(&vk, dev, CmdBeginRenderingKHR);
        LOAD_DEV_FN(&vk, dev, CmdEndRenderingKHR);
        LOAD_DEV_FN(&vk, dev, CmdSetViewport);
        LOAD_DEV_FN(&vk, dev, CmdSetScissor);
        LOAD_DEV_FN(&vk, dev, CmdBindPipeline);
        LOAD_DEV_FN(&vk, dev, CmdBindDescriptorSets);
        LOAD_DEV_FN(&vk, dev, CmdPushConstants);
        LOAD_DEV_FN(&vk, dev, CmdBindVertexBuffers);
        LOAD_DEV_FN(&vk, dev, CmdBindIndexBuffer);
        LOAD_DEV_FN(&vk, dev, CmdDrawIndexed);
        LOAD_DEV_FN(&vk, dev, CmdBlitImage);
        LOAD_DEV_FN(&vk, dev, CmdCopyImageToBuffer);
        LOAD_DEV_FN(&vk, dev, CmdWriteTimestamp2KHR);
        LOAD_DEV_FN(&vk, dev, CreateQueryPool);
        LOAD_DEV_FN(&vk, dev, DestroyQueryPool);
        LOAD_DEV_FN(&vk, dev, ResetQueryPool);
        LOAD_DEV_FN(&vk, dev, GetQueryPoolResults);
        LOAD_DEV_FN(&vk, dev, CreateSemaphore);
        LOAD_DEV_FN(&vk, dev, DestroySemaphore);
        LOAD_DEV_FN(&vk, dev, WaitSemaphores);
        LOAD_DEV_FN(&vk, dev, CreateFence);
        LOAD_DEV_FN(&vk, dev, DestroyFence);
        LOAD_DEV_FN(&vk, dev, WaitForFences);
        LOAD_DEV_FN(&vk, dev, ResetFences);
        LOAD_DEV_FN(&vk, dev, QueueSubmit);
        LOAD_DEV_FN(&vk, dev, QueueSubmit2KHR);
        LOAD_DEV_FN(&vk, dev, DeviceWaitIdle);
        if (use_mc26) {
            LOAD_DEV_FN(&vk, dev, CmdPushDescriptorSetKHR);
            if (enableAmdMarker) {
                vk.CmdWriteBufferMarker2AMD = (PFN_vkCmdWriteBufferMarker2AMD)
                    vk.GetDeviceProcAddr(dev, "vkCmdWriteBufferMarker2AMD");
            }
            if (enableCalTs) {
                vk.GetCalibratedTimestampsEXT = (PFN_vkGetCalibratedTimestampsEXT)
                    vk.GetDeviceProcAddr(dev, "vkGetCalibratedTimestampsEXT");
            }
        }

        // Diagnostic probe mirroring MC 26 VulkanDevice calibrated timestamp offset check.
        if (use_mc26 && vk.GetCalibratedTimestampsEXT) {
            VkCalibratedTimestampInfoEXT ctis[2] = {
                {
                    .sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT,
                    .timeDomain = VK_TIME_DOMAIN_DEVICE_EXT,
                },
                {
                    .sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT,
                    .timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT,
                },
            };
            uint64_t cts[2] = { 0, 0 };
            uint64_t maxDev = 0;
            VkResult cr = vk.GetCalibratedTimestampsEXT(dev, 2, ctis, cts, &maxDev);
            printf("CALIBRATED_TIMESTAMPS: rc=%d device=%llu host_monotonic=%llu maxDeviation=%llu -> %s\n",
                   (int)cr, (unsigned long long)cts[0], (unsigned long long)cts[1],
                   (unsigned long long)maxDev,
                   (cr == VK_SUCCESS && cts[0] > 0 && cts[1] > 0)
                       ? "OK"
                       : ((cr == VK_SUCCESS && cts[0] == 0) ? "WARN_ZERO_DEVICE_TS" : "WARN_ERR"));
        }

        VkQueue gfxQ = VK_NULL_HANDLE, presQ = VK_NULL_HANDLE;
        vk.GetDeviceQueue(dev, gfxFam, 0, &gfxQ);
        vk.GetDeviceQueue(dev, presFam, 0, &presQ);

        VkPhysicalDeviceMemoryProperties memProps;
        vk.GetPhysicalDeviceMemoryProperties(phys, &memProps);

        SwapBundle sb;
        memset(&sb, 0, sizeof(sb));
        const bool phase1_mc26 = (profile == GARNET_MC_PROFILE_MC26_OFFICIAL);
        const bool phase2_mc26 = (profile != GARNET_MC_PROFILE_VULKANMOD);
        if (create_swap_bundle(&vk, phys, dev, surface, &memProps, initW, initH,
                               chosenFmt, chosenMode, depthFmt, depthAspect,
                               gfxFam, presFam, phase1_mc26, &sb) != 0) {
            return 1;
        }

        OffscreenTarget ot;
        memset(&ot, 0, sizeof(ot));
        if (phase1_mc26) {
            if (create_offscreen_target(&vk, dev, &memProps, sb.extent, &ot) != 0) return 1;
        }

        // Unit cube geometry (6 faces, CW front faces in Vulkan Y-down NDC).
        const float h = 0.18f;
        const VoxelVertex verts[24] = {
            // Front (z = -h, closest to camera, shade 1.0)
            { -h, -h, -h, 1.0f }, {  h, -h, -h, 1.0f }, {  h,  h, -h, 1.0f }, { -h,  h, -h, 1.0f },
            // Back (z = +h)
            {  h, -h,  h, 0.7f }, { -h, -h,  h, 0.7f }, { -h,  h,  h, 0.7f }, {  h,  h,  h, 0.7f },
            // Left (x = -h)
            { -h, -h,  h, 0.8f }, { -h, -h, -h, 0.8f }, { -h,  h, -h, 0.8f }, { -h,  h,  h, 0.8f },
            // Right (x = +h)
            {  h, -h, -h, 0.8f }, {  h, -h,  h, 0.8f }, {  h,  h,  h, 0.8f }, {  h,  h, -h, 0.8f },
            // Top (y = -h)
            { -h, -h,  h, 0.9f }, {  h, -h,  h, 0.9f }, {  h, -h, -h, 0.9f }, { -h, -h, -h, 0.9f },
            // Bottom (y = +h)
            { -h,  h, -h, 0.6f }, {  h,  h, -h, 0.6f }, {  h,  h,  h, 0.6f }, { -h,  h,  h, 0.6f },
        };
        const uint16_t indices[36] = {
             0,  1,  2,   0,  2,  3,
             4,  5,  6,   4,  6,  7,
             8,  9, 10,   8, 10, 11,
            12, 13, 14,  12, 14, 15,
            16, 17, 18,  16, 18, 19,
            20, 21, 22,  20, 22, 23,
        };
        const VoxelInstance instances[4] = {
            // Near green drawn first; overlaps far red at (0, 0).
            { -0.04f,  0.00f, 0.35f, 0.10f, 0.85f, 0.25f },
            {  0.08f,  0.00f, 0.70f, 0.90f, 0.15f, 0.15f },
            { -0.55f, -0.50f, 0.45f, 0.15f, 0.80f, 0.90f },
            {  0.55f, -0.50f, 0.45f, 0.95f, 0.70f, 0.15f },
        };

        HostBuf vboBuf, iboBuf, instBuf, uboBuf, readbackBuf, markerBuf;
        memset(&markerBuf, 0, sizeof(markerBuf));
        if (create_host_buf(&vk, dev, &memProps, sizeof(verts), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &vboBuf) != 0) return 1;
        if (create_host_buf(&vk, dev, &memProps, sizeof(indices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &iboBuf) != 0) return 1;
        if (create_host_buf(&vk, dev, &memProps, sizeof(instances), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &instBuf) != 0) return 1;
        if (create_host_buf(&vk, dev, &memProps, sizeof(FrameUBO), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &uboBuf) != 0) return 1;
        // Allocate staging readback buffer large enough for both 640x360 and 854x480 (plus Retina headroom).
        const VkDeviceSize maxReadbackBytes = 2048ull * 2048ull * 4ull;
        if (create_host_buf(&vk, dev, &memProps, maxReadbackBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &readbackBuf) != 0) return 1;
        if (use_mc26 && vk.CmdWriteBufferMarker2AMD) {
            if (create_host_buf(&vk, dev, &memProps, 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &markerBuf) != 0) return 1;
        }

        memcpy(vboBuf.mapped, verts, sizeof(verts));
        memcpy(iboBuf.mapped, indices, sizeof(indices));
        memcpy(instBuf.mapped, instances, sizeof(instances));

        // Shaders shared by VulkanMod and MC 26 pipelines.
        VkShaderModuleCreateInfo vsmci = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(kVoxelVertSpv),
            .pCode = kVoxelVertSpv,
        };
        VkShaderModuleCreateInfo fsmci = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(kVoxelFragSpv),
            .pCode = kVoxelFragSpv,
        };
        VkShaderModule vertMod = VK_NULL_HANDLE, fragMod = VK_NULL_HANDLE;
        VK_CHECK(vk.CreateShaderModule(dev, &vsmci, NULL, &vertMod), "vkCreateShaderModule(vert)");
        VK_CHECK(vk.CreateShaderModule(dev, &fsmci, NULL, &fragMod), "vkCreateShaderModule(frag)");

        VkDescriptorSetLayoutBinding uboBind = {
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
        };
        VkPipelineShaderStageCreateInfo stages[2] = {
            {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_VERTEX_BIT,
                .module = vertMod,
                .pName = "main",
            },
            {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                .module = fragMod,
                .pName = "main",
            },
        };
        VkVertexInputBindingDescription vbinds[2] = {
            { .binding = 0, .stride = sizeof(VoxelVertex), .inputRate = VK_VERTEX_INPUT_RATE_VERTEX },
            { .binding = 1, .stride = sizeof(VoxelInstance), .inputRate = VK_VERTEX_INPUT_RATE_INSTANCE },
        };
        VkVertexInputAttributeDescription vattrs[4] = {
            { .location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = offsetof(VoxelVertex, x) },
            { .location = 1, .binding = 0, .format = VK_FORMAT_R32_SFLOAT, .offset = offsetof(VoxelVertex, shade) },
            { .location = 2, .binding = 1, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = offsetof(VoxelInstance, ox) },
            { .location = 3, .binding = 1, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = offsetof(VoxelInstance, r) },
        };
        VkPipelineVertexInputStateCreateInfo vi = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .vertexBindingDescriptionCount = 2,
            .pVertexBindingDescriptions = vbinds,
            .vertexAttributeDescriptionCount = 4,
            .pVertexAttributeDescriptions = vattrs,
        };
        VkPipelineInputAssemblyStateCreateInfo ia = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        };
        VkPipelineViewportStateCreateInfo vps = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .viewportCount = 1,
            .scissorCount = 1,
        };
        VkPipelineRasterizationStateCreateInfo rs = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_BACK_BIT,
            .frontFace = VK_FRONT_FACE_CLOCKWISE,
            .lineWidth = 1.0f,
        };
        VkPipelineMultisampleStateCreateInfo ms = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
        };
        VkPipelineDepthStencilStateCreateInfo ds = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
            .depthTestEnable = VK_TRUE,
            .depthWriteEnable = VK_TRUE,
            .depthCompareOp = VK_COMPARE_OP_LESS,
        };
        VkPipelineColorBlendAttachmentState cbAtt = {
            .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                              VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
        };
        VkPipelineColorBlendStateCreateInfo cb = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = 1,
            .pAttachments = &cbAtt,
        };
        const VkDynamicState dynStates[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo dyn = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
            .dynamicStateCount = 2,
            .pDynamicStates = dynStates,
        };

        // VulkanMod descriptor set + direct-swapchain pipeline.
        VkDescriptorSetLayout dsLayout = VK_NULL_HANDLE;
        VkDescriptorPool dsPool = VK_NULL_HANDLE;
        VkDescriptorSet descSet = VK_NULL_HANDLE;
        VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
        VkPipeline pipe = VK_NULL_HANDLE;
        if (use_vm) {
            VkDescriptorSetLayoutCreateInfo dslci = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                .bindingCount = 1,
                .pBindings = &uboBind,
            };
            VK_CHECK(vk.CreateDescriptorSetLayout(dev, &dslci, NULL, &dsLayout), "vkCreateDescriptorSetLayout");

            VkDescriptorPoolSize poolSize = { .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1 };
            VkDescriptorPoolCreateInfo dpci = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                .maxSets = 1,
                .poolSizeCount = 1,
                .pPoolSizes = &poolSize,
            };
            VK_CHECK(vk.CreateDescriptorPool(dev, &dpci, NULL, &dsPool), "vkCreateDescriptorPool");

            VkDescriptorSetAllocateInfo dsai = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                .descriptorPool = dsPool,
                .descriptorSetCount = 1,
                .pSetLayouts = &dsLayout,
            };
            VK_CHECK(vk.AllocateDescriptorSets(dev, &dsai, &descSet), "vkAllocateDescriptorSets");

            VkDescriptorBufferInfo dbi = { .buffer = uboBuf.buf, .offset = 0, .range = sizeof(FrameUBO) };
            VkWriteDescriptorSet wds = {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = descSet,
                .dstBinding = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                .pBufferInfo = &dbi,
            };
            vk.UpdateDescriptorSets(dev, 1, &wds, 0, NULL);

            VkPushConstantRange pcRange = {
                .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
                .offset = 0,
                .size = sizeof(PushData),
            };
            VkPipelineLayoutCreateInfo plci = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .setLayoutCount = 1,
                .pSetLayouts = &dsLayout,
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &pcRange,
            };
            VK_CHECK(vk.CreatePipelineLayout(dev, &plci, NULL, &pipeLayout), "vkCreatePipelineLayout");

            VkPipelineRenderingCreateInfoKHR prci = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
                .colorAttachmentCount = 1,
                .pColorAttachmentFormats = &sb.colorFormat,
                .depthAttachmentFormat = depthFmt,
                .stencilAttachmentFormat = (depthAspect & VK_IMAGE_ASPECT_STENCIL_BIT)
                    ? depthFmt : VK_FORMAT_UNDEFINED,
            };
            VkGraphicsPipelineCreateInfo gpci = {
                .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                .pNext = &prci,
                .stageCount = 2,
                .pStages = stages,
                .pVertexInputState = &vi,
                .pInputAssemblyState = &ia,
                .pViewportState = &vps,
                .pRasterizationState = &rs,
                .pMultisampleState = &ms,
                .pDepthStencilState = &ds,
                .pColorBlendState = &cb,
                .pDynamicState = &dyn,
                .layout = pipeLayout,
                .renderPass = VK_NULL_HANDLE,
            };
            VK_CHECK(vk.CreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe), "vkCreateGraphicsPipelines");
        }

        // Official MC 26 RenderPearl pipeline (push descriptors, vertex attribute divisor, offscreen RGBA8 + D32F).
        VkDescriptorSetLayout mc26DsLayout = VK_NULL_HANDLE;
        VkPipelineLayout mc26PipeLayout = VK_NULL_HANDLE;
        VkPipeline mc26Pipe = VK_NULL_HANDLE;
        if (use_mc26) {
            VkDescriptorSetLayoutCreateInfo mc26Dslci = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                .bindingCount = 1,
                .pBindings = &uboBind,
            };
            VK_CHECK(vk.CreateDescriptorSetLayout(dev, &mc26Dslci, NULL, &mc26DsLayout),
                     "vkCreateDescriptorSetLayout(mc26-push)");

            VkPushConstantRange mc26PcRange = {
                .stageFlags = VK_SHADER_STAGE_ALL_GRAPHICS,
                .offset = 0,
                .size = sizeof(PushData),
            };
            VkPipelineLayoutCreateInfo mc26Plci = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .setLayoutCount = 1,
                .pSetLayouts = &mc26DsLayout,
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &mc26PcRange,
            };
            VK_CHECK(vk.CreatePipelineLayout(dev, &mc26Plci, NULL, &mc26PipeLayout),
                     "vkCreatePipelineLayout(mc26)");

            VkVertexInputBindingDivisorDescriptionEXT vdivDesc = {
                .binding = 1,
                .divisor = 1,
            };
            VkPipelineVertexInputDivisorStateCreateInfoEXT vdivState = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                .vertexBindingDivisorCount = 1,
                .pVertexBindingDivisors = &vdivDesc,
            };
            VkPipelineVertexInputStateCreateInfo mc26Vi = vi;
            mc26Vi.pNext = &vdivState;

            VkFormat mc26ColorFmt = VK_FORMAT_R8G8B8A8_UNORM;
            VkPipelineRenderingCreateInfoKHR mc26Prci = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
                .colorAttachmentCount = 1,
                .pColorAttachmentFormats = &mc26ColorFmt,
                .depthAttachmentFormat = VK_FORMAT_D32_SFLOAT,
                .stencilAttachmentFormat = VK_FORMAT_UNDEFINED,
            };
            VkGraphicsPipelineCreateInfo mc26Gpci = {
                .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                .pNext = &mc26Prci,
                .stageCount = 2,
                .pStages = stages,
                .pVertexInputState = &mc26Vi,
                .pInputAssemblyState = &ia,
                .pViewportState = &vps,
                .pRasterizationState = &rs,
                .pMultisampleState = &ms,
                .pDepthStencilState = &ds,
                .pColorBlendState = &cb,
                .pDynamicState = &dyn,
                .layout = mc26PipeLayout,
                .renderPass = VK_NULL_HANDLE,
            };
            VK_CHECK(vk.CreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &mc26Gpci, NULL, &mc26Pipe),
                     "vkCreateGraphicsPipelines(mc26)");
        }

        vk.DestroyShaderModule(dev, vertMod, NULL);
        vk.DestroyShaderModule(dev, fragMod, NULL);

        // Command pool, command buffer, query pool, and sync objects.
        VkCommandPoolCreateInfo cpci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = gfxFam,
        };
        VkCommandPool cmdPool = VK_NULL_HANDLE;
        VK_CHECK(vk.CreateCommandPool(dev, &cpci, NULL, &cmdPool), "vkCreateCommandPool");

        VkCommandBufferAllocateInfo cbai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = cmdPool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VK_CHECK(vk.AllocateCommandBuffers(dev, &cbai, &cmd), "vkAllocateCommandBuffers");

        VkSemaphoreCreateInfo semci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkSemaphore imgAvail = VK_NULL_HANDLE, renderDone = VK_NULL_HANDLE;
        VK_CHECK(vk.CreateSemaphore(dev, &semci, NULL, &imgAvail), "vkCreateSemaphore(imgAvail)");
        VK_CHECK(vk.CreateSemaphore(dev, &semci, NULL, &renderDone), "vkCreateSemaphore(renderDone)");

        VkFenceCreateInfo fci = {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,
        };
        VkFence fence = VK_NULL_HANDLE;
        VK_CHECK(vk.CreateFence(dev, &fci, NULL, &fence), "vkCreateFence");

        VkSemaphore timelineSem = VK_NULL_HANDLE;
        VkQueryPool tsPool = VK_NULL_HANDLE;
        uint64_t timelineVal = 0;
        if (use_mc26) {
            VkSemaphoreTypeCreateInfo stci = {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
                .initialValue = 0,
            };
            VkSemaphoreCreateInfo tsci = {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                .pNext = &stci,
            };
            VK_CHECK(vk.CreateSemaphore(dev, &tsci, NULL, &timelineSem), "vkCreateSemaphore(timeline)");

            VkQueryPoolCreateInfo qpci = {
                .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                .queryType = VK_QUERY_TYPE_TIMESTAMP,
                .queryCount = 2,
            };
            VK_CHECK(vk.CreateQueryPool(dev, &qpci, NULL, &tsPool), "vkCreateQueryPool(timestamp)");
        }

        // Phase 1: Initial 640x360 render, present, and readback oracle.
        if (phase1_mc26) {
            if (render_phase_mc26(&vk, dev, gfxQ, presQ, &sb, &ot, mc26Pipe, mc26PipeLayout,
                                  &uboBuf, &vboBuf, &iboBuf, &instBuf, &readbackBuf,
                                  markerBuf.buf ? &markerBuf : NULL, tsPool, cmd,
                                  imgAvail, renderDone, timelineSem, &timelineVal,
                                  frames_per_phase, "mc26-init") != 0) {
                return 1;
            }
        } else {
            if (render_phase(&vk, dev, gfxQ, presQ, &sb, pipe, pipeLayout, descSet,
                             &uboBuf, &vboBuf, &iboBuf, &instBuf, &readbackBuf,
                             cmd, imgAvail, renderDone, fence, frames_per_phase, "initial") != 0) {
                return 1;
            }
        }

        // Phase 2: Live window + CAMetalLayer + swapchain resize to 854x480 (Minecraft default).
        const uint32_t resW = 854, resH = 480;
        VK_CHECK(vk.DeviceWaitIdle(dev), "vkDeviceWaitIdle(pre-resize)");
        [window setContentSize:NSMakeSize(resW, resH)];
        metalLayer.drawableSize = CGSizeMake(resW, resH);
        pump_runloop(0.08);

        if (create_swap_bundle(&vk, phys, dev, surface, &memProps, resW, resH,
                               chosenFmt, chosenMode, depthFmt, depthAspect,
                               gfxFam, presFam, phase2_mc26, &sb) != 0) {
            return 1;
        }
        if ((VkDeviceSize)sb.extent.width * (VkDeviceSize)sb.extent.height * 4ull > readbackBuf.size) {
            return fail_msg("resized swapchain exceeds staging readback buffer size");
        }
        if (phase2_mc26) {
            if (create_offscreen_target(&vk, dev, &memProps, sb.extent, &ot) != 0) return 1;
            if (render_phase_mc26(&vk, dev, gfxQ, presQ, &sb, &ot, mc26Pipe, mc26PipeLayout,
                                  &uboBuf, &vboBuf, &iboBuf, &instBuf, &readbackBuf,
                                  markerBuf.buf ? &markerBuf : NULL, tsPool, cmd,
                                  imgAvail, renderDone, timelineSem, &timelineVal,
                                  frames_per_phase, "mc26-res") != 0) {
                return 1;
            }
        } else {
            if (render_phase(&vk, dev, gfxQ, presQ, &sb, pipe, pipeLayout, descSet,
                             &uboBuf, &vboBuf, &iboBuf, &instBuf, &readbackBuf,
                             cmd, imgAvail, renderDone, fence, frames_per_phase, "resized") != 0) {
                return 1;
            }
        }

        // Clean teardown.
        VK_CHECK(vk.DeviceWaitIdle(dev), "vkDeviceWaitIdle(teardown)");
        if (tsPool) vk.DestroyQueryPool(dev, tsPool, NULL);
        if (timelineSem) vk.DestroySemaphore(dev, timelineSem, NULL);
        vk.DestroyFence(dev, fence, NULL);
        vk.DestroySemaphore(dev, renderDone, NULL);
        vk.DestroySemaphore(dev, imgAvail, NULL);
        vk.DestroyCommandPool(dev, cmdPool, NULL);
        if (mc26Pipe) vk.DestroyPipeline(dev, mc26Pipe, NULL);
        if (mc26PipeLayout) vk.DestroyPipelineLayout(dev, mc26PipeLayout, NULL);
        if (mc26DsLayout) vk.DestroyDescriptorSetLayout(dev, mc26DsLayout, NULL);
        if (pipe) vk.DestroyPipeline(dev, pipe, NULL);
        if (pipeLayout) vk.DestroyPipelineLayout(dev, pipeLayout, NULL);
        if (dsPool) vk.DestroyDescriptorPool(dev, dsPool, NULL);
        if (dsLayout) vk.DestroyDescriptorSetLayout(dev, dsLayout, NULL);
        destroy_offscreen_target(&vk, dev, &ot);
        if (markerBuf.buf) destroy_host_buf(&vk, dev, &markerBuf);
        destroy_host_buf(&vk, dev, &readbackBuf);
        destroy_host_buf(&vk, dev, &uboBuf);
        destroy_host_buf(&vk, dev, &instBuf);
        destroy_host_buf(&vk, dev, &iboBuf);
        destroy_host_buf(&vk, dev, &vboBuf);
        destroy_swap_bundle(&vk, dev, &sb, false);
        vk.DestroyDevice(dev, NULL);
        vk.DestroySurfaceKHR(instance, surface, NULL);
        vk.DestroyInstance(instance, NULL);
        [window orderOut:nil];
        [window close];
        /* Keep dlopen handle resident: wsi_common_metal_layer registers ObjC objects in the autorelease pool. */
        (void)dl;

        printf("VULKAN_MINECRAFT_PREP_PASS: profile=%s gpu=\"%s\" api=%u.%u.%u vm_ready=%d mc26_ready=%d frames=%d depthFmt=%d final=%ux%u\n",
               garnet_mc_profile_name(profile),
               props.deviceName,
               VK_API_VERSION_MAJOR(props.apiVersion),
               VK_API_VERSION_MINOR(props.apiVersion),
               VK_API_VERSION_PATCH(props.apiVersion),
               vmReady ? 1 : 0, mc26Ready ? 1 : 0,
               frames_per_phase * 2, (int)depthFmt,
               sb.extent.width, sb.extent.height);
        return 0;
    }
}
