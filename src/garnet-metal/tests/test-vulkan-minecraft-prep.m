// Self-contained macOS VulkanMod 1.21.x / LWJGL3 / GLFW prep harness for Garnet RADV.
// Exercises: dynamic libvulkan.1.dylib loading (rejecting MoltenVK fallback by default),
// VK_EXT_metal_surface + CAMetalLayer, Vulkan 1.2 + VulkanMod required extensions/features/
// queues/depth format audit, VK_KHR_dynamic_rendering voxel chunk pipeline (UBO + push constants
// + indexed instanced cubes + depth test), multi-frame present, staging readback pixel-parity
// oracle, and live window + swapchain resize.
//
// Build & run on macOS via:
//   VK_ICD_FILENAMES=/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/vulkan/radeon_icd.x86_64.json \
//     bash src/garnet-metal/tests/run-metal-test.sh --appkit --quartz --vk-inc /path/to/vulkan/include \
//       vulkan-minecraft-prep /tmp/vk-mc-prep

#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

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
    PFN_vkCmdBeginRenderingKHR CmdBeginRenderingKHR;
    PFN_vkCmdEndRenderingKHR CmdEndRenderingKHR;
    PFN_vkCmdSetViewport CmdSetViewport;
    PFN_vkCmdSetScissor CmdSetScissor;
    PFN_vkCmdBindPipeline CmdBindPipeline;
    PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets;
    PFN_vkCmdPushConstants CmdPushConstants;
    PFN_vkCmdBindVertexBuffers CmdBindVertexBuffers;
    PFN_vkCmdBindIndexBuffer CmdBindIndexBuffer;
    PFN_vkCmdDrawIndexed CmdDrawIndexed;
    PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
    PFN_vkCreateSemaphore CreateSemaphore;
    PFN_vkDestroySemaphore DestroySemaphore;
    PFN_vkCreateFence CreateFence;
    PFN_vkDestroyFence DestroyFence;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkResetFences ResetFences;
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkDeviceWaitIdle DeviceWaitIdle;
} VkFns;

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
    uint32_t imgCount = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && imgCount > caps.maxImageCount) imgCount = caps.maxImageCount;

    // VulkanMod requires COLOR_ATTACHMENT | SAMPLED; we also need TRANSFER_SRC for pixel readback.
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (caps.supportedUsageFlags & VK_IMAGE_USAGE_SAMPLED_BIT) {
        usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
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
    sb->views = calloc(sb->imageCount, sizeof(VkImageView));
    if (!sb->images || !sb->views) return fail_msg("OOM allocating swapchain arrays");
    VK_CHECK(vk->GetSwapchainImagesKHR(dev, sb->handle, &sb->imageCount, sb->images), "vkGetSwapchainImagesKHR");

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
    printf("SWAPCHAIN: extent=%ux%u images=%u colorFmt=%d depthFmt=%d usage=0x%x (sampled=%s)\n",
           ext.width, ext.height, sb->imageCount, (int)sb->colorFormat, (int)depthFmt, usage,
           (usage & VK_IMAGE_USAGE_SAMPLED_BIT) ? "yes" : "no");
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

int main(int argc, const char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        const char *vk_lib_arg = NULL;
        bool allow_moltenvk = false;
        int frames_per_phase = 4;
        bool prefer_immediate = false;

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
            }
        }

        const char *used_lib = NULL;
        void *dl = open_vulkan_loader(vk_lib_arg, &used_lib);
        if (!dl) {
            return fail_msg("unable to dlopen libvulkan.1.dylib or libvulkan_radeon.dylib (set --vulkan-lib or GARNET_VULKAN_LIB)");
        }
        printf("LOADER: %s (VK_ICD_FILENAMES=%s, VK_DRIVER_FILES=%s)\n",
               used_lib,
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
            return fail_msg("VulkanMod requires instance version >= 1.2");
        }

        uint32_t iextCount = 0;
        VK_CHECK(vk.EnumerateInstanceExtensionProperties(NULL, &iextCount, NULL), "EnumerateInstanceExt(count)");
        VkExtensionProperties *iexts = calloc(iextCount ? iextCount : 1, sizeof(VkExtensionProperties));
        if (!iexts) return fail_msg("OOM");
        VK_CHECK(vk.EnumerateInstanceExtensionProperties(NULL, &iextCount, iexts), "EnumerateInstanceExt");

        bool hasSurface = has_ext(iexts, iextCount, VK_KHR_SURFACE_EXTENSION_NAME);
        bool hasMetalSurface = has_ext(iexts, iextCount, GARNET_VK_EXT_METAL_SURFACE_NAME);
        bool hasMvkSurface = has_ext(iexts, iextCount, "VK_MVK_macos_surface");
        bool hasPortability = has_ext(iexts, iextCount, "VK_KHR_portability_enumeration");
        printf("INSTANCE_EXTS: count=%u VK_KHR_surface=%d VK_EXT_metal_surface=%d VK_MVK_macos_surface=%d portability=%d\n",
               iextCount, hasSurface, hasMetalSurface, hasMvkSurface, hasPortability);
        free(iexts);
        if (!hasSurface || !hasMetalSurface) {
            return fail_msg("required VK_KHR_surface or VK_EXT_metal_surface not advertised");
        }

        const char *reqInstExts[2] = {
            VK_KHR_SURFACE_EXTENSION_NAME,
            GARNET_VK_EXT_METAL_SURFACE_NAME,
        };
        VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "GarnetVulkanMinecraftPrep",
            .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
            .pEngineName = "VulkanModPrep",
            .engineVersion = VK_MAKE_VERSION(1, 21, 0),
            .apiVersion = VK_API_VERSION_1_2,
        };
        VkInstanceCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pApplicationInfo = &appInfo,
            .enabledExtensionCount = 2,
            .ppEnabledExtensionNames = reqInstExts,
        };
        VkInstance instance = VK_NULL_HANDLE;
        VK_CHECK(vk.CreateInstance(&ici, NULL, &instance), "vkCreateInstance");

        LOAD_INST_FN(&vk, instance, DestroyInstance);
        LOAD_INST_FN(&vk, instance, EnumeratePhysicalDevices);
        LOAD_INST_FN(&vk, instance, GetPhysicalDeviceProperties);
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

        // Create NSWindow + CAMetalLayer (matching GLFW Cocoa surface creation).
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
            return fail_msg("selected device is MoltenVK; ensure VK_ICD_FILENAMES points to Garnet radeon ICD and libvulkan.1.dylib is loaded");
        }
        if (props.apiVersion < VK_API_VERSION_1_2) {
            return fail_msg("physical device apiVersion < 1.2 (VulkanMod requires Vulkan 1.2)");
        }

        // Audit VulkanMod required + optional device extensions.
        uint32_t dextCount = 0;
        VK_CHECK(vk.EnumerateDeviceExtensionProperties(phys, NULL, &dextCount, NULL), "EnumerateDeviceExt(count)");
        VkExtensionProperties *dexts = calloc(dextCount ? dextCount : 1, sizeof(VkExtensionProperties));
        if (!dexts) return fail_msg("OOM");
        VK_CHECK(vk.EnumerateDeviceExtensionProperties(phys, NULL, &dextCount, dexts), "EnumerateDeviceExt");
        bool hasSwapchain = has_ext(dexts, dextCount, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        bool hasDynRender = has_ext(dexts, dextCount, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
        bool hasSync2 = has_ext(dexts, dextCount, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
        bool hasMultiDraw = has_ext(dexts, dextCount, VK_EXT_MULTI_DRAW_EXTENSION_NAME);
        bool hasAmdMarker = has_ext(dexts, dextCount, VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
        printf("DEVICE_EXTS: count=%u swapchain=%d dynamic_rendering=%d sync2=%d [opt: multi_draw=%d amd_marker=%d]\n",
               dextCount, hasSwapchain, hasDynRender, hasSync2, hasMultiDraw, hasAmdMarker);
        free(dexts);
        if (!hasSwapchain || !hasDynRender || !hasSync2) {
            return fail_msg("missing required VulkanMod device extension (swapchain / dynamic_rendering / sync2)");
        }

        // Audit VulkanMod required features via Features2 chain.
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
        VkPhysicalDeviceFeatures2 f2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            .pNext = &f11,
        };
        vk.GetPhysicalDeviceFeatures2(phys, &f2);
        printf("FEATURES: aniso=%u logicOp=%u mdi=%u wideLines=%u drawParams=%u hostQueryReset=%u filterMinmax=%u dynRender=%u sync2=%u\n",
               f2.features.samplerAnisotropy, f2.features.logicOp,
               f2.features.multiDrawIndirect, f2.features.wideLines,
               f11.shaderDrawParameters, f12.hostQueryReset, f12.samplerFilterMinmax,
               drf.dynamicRendering, s2f.synchronization2);
        if (!f2.features.samplerAnisotropy || !f2.features.logicOp ||
            !f2.features.multiDrawIndirect || !f2.features.wideLines ||
            !f11.shaderDrawParameters || !f12.hostQueryReset ||
            !f12.samplerFilterMinmax || !drf.dynamicRendering || !s2f.synchronization2) {
            return fail_msg("one or more VulkanMod-required physical device features are unsupported");
        }

        // Queue discovery matching VulkanMod roles (graphics, present, compute, transfer).
        uint32_t qfCount = 0;
        vk.GetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, NULL);
        VkQueueFamilyProperties *qfs = calloc(qfCount ? qfCount : 1, sizeof(VkQueueFamilyProperties));
        if (!qfs) return fail_msg("OOM");
        vk.GetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, qfs);
        uint32_t gfxFam = UINT32_MAX, presFam = UINT32_MAX, compFam = UINT32_MAX, xferFam = UINT32_MAX;
        for (uint32_t i = 0; i < qfCount; i++) {
            VkBool32 sup = VK_FALSE;
            vk.GetPhysicalDeviceSurfaceSupportKHR(phys, i, surface, &sup);
            if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && gfxFam == UINT32_MAX) gfxFam = i;
            if (sup && (presFam == UINT32_MAX || i == gfxFam)) presFam = i;
            if ((qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && compFam == UINT32_MAX) compFam = i;
            if ((qfs[i].queueFlags & VK_QUEUE_TRANSFER_BIT) && !(qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) && xferFam == UINT32_MAX) xferFam = i;
        }
        if (compFam == UINT32_MAX) compFam = gfxFam;
        if (xferFam == UINT32_MAX) xferFam = compFam;
        free(qfs);
        printf("QUEUES: families=%u gfx=%u present=%u compute=%u transfer=%u\n",
               qfCount, gfxFam, presFam, compFam, xferFam);
        if (gfxFam == UINT32_MAX || presFam == UINT32_MAX) {
            return fail_msg("failed to find graphics and present queue families");
        }

        // Depth format selection matching VulkanMod priority order.
        const VkFormat depthCandidates[4] = {
            VK_FORMAT_D24_UNORM_S8_UINT,
            VK_FORMAT_X8_D24_UNORM_PACK32,
            VK_FORMAT_D32_SFLOAT,
            VK_FORMAT_D32_SFLOAT_S8_UINT,
        };
        VkFormat depthFmt = VK_FORMAT_UNDEFINED;
        VkImageAspectFlags depthAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        for (int i = 0; i < 4; i++) {
            VkFormatProperties fp;
            vk.GetPhysicalDeviceFormatProperties(phys, depthCandidates[i], &fp);
            if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
                depthFmt = depthCandidates[i];
                if (depthFmt == VK_FORMAT_D24_UNORM_S8_UINT || depthFmt == VK_FORMAT_D32_SFLOAT_S8_UINT) {
                    depthAspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
                }
                break;
            }
        }
        if (depthFmt == VK_FORMAT_UNDEFINED) return fail_msg("no supported VulkanMod depth format");

        // Surface format & present mode selection.
        uint32_t sfCount = 0;
        VK_CHECK(vk.GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &sfCount, NULL), "SurfaceFormats(count)");
        if (sfCount == 0) return fail_msg("0 surface formats");
        VkSurfaceFormatKHR *sfs = calloc(sfCount, sizeof(VkSurfaceFormatKHR));
        if (!sfs) return fail_msg("OOM");
        VK_CHECK(vk.GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &sfCount, sfs), "SurfaceFormats");
        VkSurfaceFormatKHR chosenFmt = sfs[0];
        for (uint32_t i = 0; i < sfCount; i++) {
            if ((sfs[i].format == VK_FORMAT_B8G8R8A8_UNORM || sfs[i].format == VK_FORMAT_R8G8B8A8_UNORM) &&
                sfs[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                chosenFmt = sfs[i];
                break;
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
        bool hasFifo = false, hasImm = false;
        VkPresentModeKHR chosenMode = VK_PRESENT_MODE_FIFO_KHR;
        for (uint32_t i = 0; i < pmCount; i++) {
            if (pms[i] == VK_PRESENT_MODE_FIFO_KHR) hasFifo = true;
            if (pms[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) hasImm = true;
        }
        if (prefer_immediate && hasImm) chosenMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        else if (hasFifo) chosenMode = VK_PRESENT_MODE_FIFO_KHR;
        else if (pmCount > 0) chosenMode = pms[0];
        printf("SURFACE: formats=%u chosenFmt=%d colorSpace=%d presentModes=%u fifo=%d immediate=%d chosenMode=%d\n",
               sfCount, (int)chosenFmt.format, (int)chosenFmt.colorSpace,
               pmCount, hasFifo, hasImm, (int)chosenMode);
        free(pms);

        // Create logical device enabling VulkanMod's required features & extensions.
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
        const char *reqDevExts[3] = {
            VK_KHR_SWAPCHAIN_EXTENSION_NAME,
            VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME,
            VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
        };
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
            .samplerFilterMinmax = VK_TRUE,
        };
        VkPhysicalDeviceVulkan11Features en11 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
            .pNext = &en12,
            .shaderDrawParameters = VK_TRUE,
        };
        VkPhysicalDeviceFeatures enCore = {
            .samplerAnisotropy = VK_TRUE,
            .logicOp = VK_TRUE,
            .multiDrawIndirect = VK_TRUE,
            .wideLines = VK_TRUE,
        };
        VkDeviceCreateInfo dci = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .pNext = &en11,
            .queueCreateInfoCount = qciCount,
            .pQueueCreateInfos = qcis,
            .enabledExtensionCount = 3,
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
        LOAD_DEV_FN(&vk, dev, CmdCopyImageToBuffer);
        LOAD_DEV_FN(&vk, dev, CreateSemaphore);
        LOAD_DEV_FN(&vk, dev, DestroySemaphore);
        LOAD_DEV_FN(&vk, dev, CreateFence);
        LOAD_DEV_FN(&vk, dev, DestroyFence);
        LOAD_DEV_FN(&vk, dev, WaitForFences);
        LOAD_DEV_FN(&vk, dev, ResetFences);
        LOAD_DEV_FN(&vk, dev, QueueSubmit);
        LOAD_DEV_FN(&vk, dev, DeviceWaitIdle);

        VkQueue gfxQ = VK_NULL_HANDLE, presQ = VK_NULL_HANDLE;
        vk.GetDeviceQueue(dev, gfxFam, 0, &gfxQ);
        vk.GetDeviceQueue(dev, presFam, 0, &presQ);

        VkPhysicalDeviceMemoryProperties memProps;
        vk.GetPhysicalDeviceMemoryProperties(phys, &memProps);

        SwapBundle sb;
        memset(&sb, 0, sizeof(sb));
        if (create_swap_bundle(&vk, phys, dev, surface, &memProps, initW, initH,
                               chosenFmt, chosenMode, depthFmt, depthAspect,
                               gfxFam, presFam, &sb) != 0) {
            return 1;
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

        HostBuf vboBuf, iboBuf, instBuf, uboBuf, readbackBuf;
        if (create_host_buf(&vk, dev, &memProps, sizeof(verts), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &vboBuf) != 0) return 1;
        if (create_host_buf(&vk, dev, &memProps, sizeof(indices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &iboBuf) != 0) return 1;
        if (create_host_buf(&vk, dev, &memProps, sizeof(instances), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &instBuf) != 0) return 1;
        if (create_host_buf(&vk, dev, &memProps, sizeof(FrameUBO), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &uboBuf) != 0) return 1;
        // Allocate staging readback buffer large enough for both 640x360 and 854x480 (plus Retina headroom).
        const VkDeviceSize maxReadbackBytes = 2048ull * 2048ull * 4ull;
        if (create_host_buf(&vk, dev, &memProps, maxReadbackBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &readbackBuf) != 0) return 1;

        memcpy(vboBuf.mapped, verts, sizeof(verts));
        memcpy(iboBuf.mapped, indices, sizeof(indices));
        memcpy(instBuf.mapped, instances, sizeof(instances));

        // Descriptor set for FrameUBO.
        VkDescriptorSetLayoutBinding uboBind = {
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
        };
        VkDescriptorSetLayoutCreateInfo dslci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 1,
            .pBindings = &uboBind,
        };
        VkDescriptorSetLayout dsLayout = VK_NULL_HANDLE;
        VK_CHECK(vk.CreateDescriptorSetLayout(dev, &dslci, NULL, &dsLayout), "vkCreateDescriptorSetLayout");

        VkDescriptorPoolSize poolSize = { .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1 };
        VkDescriptorPoolCreateInfo dpci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 1,
            .poolSizeCount = 1,
            .pPoolSizes = &poolSize,
        };
        VkDescriptorPool dsPool = VK_NULL_HANDLE;
        VK_CHECK(vk.CreateDescriptorPool(dev, &dpci, NULL, &dsPool), "vkCreateDescriptorPool");

        VkDescriptorSetAllocateInfo dsai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = dsPool,
            .descriptorSetCount = 1,
            .pSetLayouts = &dsLayout,
        };
        VkDescriptorSet descSet = VK_NULL_HANDLE;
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

        // Shaders & dynamic-rendering graphics pipeline.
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
        VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
        VK_CHECK(vk.CreatePipelineLayout(dev, &plci, NULL, &pipeLayout), "vkCreatePipelineLayout");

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
        VkPipeline pipe = VK_NULL_HANDLE;
        VK_CHECK(vk.CreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe), "vkCreateGraphicsPipelines");
        vk.DestroyShaderModule(dev, vertMod, NULL);
        vk.DestroyShaderModule(dev, fragMod, NULL);

        // Command pool, command buffer, and sync objects.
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

        // Phase 1: Initial 640x360 render, present, and readback oracle.
        if (render_phase(&vk, dev, gfxQ, presQ, &sb, pipe, pipeLayout, descSet,
                         &uboBuf, &vboBuf, &iboBuf, &instBuf, &readbackBuf,
                         cmd, imgAvail, renderDone, fence, frames_per_phase, "initial") != 0) {
            return 1;
        }

        // Phase 2: Live window + CAMetalLayer + swapchain resize to 854x480 (Minecraft default).
        const uint32_t resW = 854, resH = 480;
        VK_CHECK(vk.DeviceWaitIdle(dev), "vkDeviceWaitIdle(pre-resize)");
        [window setContentSize:NSMakeSize(resW, resH)];
        metalLayer.drawableSize = CGSizeMake(resW, resH);
        pump_runloop(0.08);

        if (create_swap_bundle(&vk, phys, dev, surface, &memProps, resW, resH,
                               chosenFmt, chosenMode, depthFmt, depthAspect,
                               gfxFam, presFam, &sb) != 0) {
            return 1;
        }
        if ((VkDeviceSize)sb.extent.width * (VkDeviceSize)sb.extent.height * 4ull > readbackBuf.size) {
            return fail_msg("resized swapchain exceeds staging readback buffer size");
        }
        if (render_phase(&vk, dev, gfxQ, presQ, &sb, pipe, pipeLayout, descSet,
                         &uboBuf, &vboBuf, &iboBuf, &instBuf, &readbackBuf,
                         cmd, imgAvail, renderDone, fence, frames_per_phase, "resized") != 0) {
            return 1;
        }

        // Clean teardown.
        VK_CHECK(vk.DeviceWaitIdle(dev), "vkDeviceWaitIdle(teardown)");
        vk.DestroyFence(dev, fence, NULL);
        vk.DestroySemaphore(dev, renderDone, NULL);
        vk.DestroySemaphore(dev, imgAvail, NULL);
        vk.DestroyCommandPool(dev, cmdPool, NULL);
        vk.DestroyPipeline(dev, pipe, NULL);
        vk.DestroyPipelineLayout(dev, pipeLayout, NULL);
        vk.DestroyDescriptorPool(dev, dsPool, NULL);
        vk.DestroyDescriptorSetLayout(dev, dsLayout, NULL);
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

        printf("VULKAN_MINECRAFT_PREP_PASS: gpu=\"%s\" api=%u.%u.%u frames=%d depthFmt=%d final=%ux%u\n",
               props.deviceName,
               VK_API_VERSION_MAJOR(props.apiVersion),
               VK_API_VERSION_MINOR(props.apiVersion),
               VK_API_VERSION_PATCH(props.apiVersion),
               frames_per_phase * 2, (int)depthFmt,
               sb.extent.width, sb.extent.height);
        return 0;
    }
}
