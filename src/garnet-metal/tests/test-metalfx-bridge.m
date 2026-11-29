#include "../GarnetDevice.m"
#include "../../garnet-fx/garnet_fsr3_dispatch.h"
#include <math.h>

static void fx_require(BOOL condition, const char *message) {
    if (!condition) {
        fprintf(stderr, "MetalFX bridge: %s\n", message);
        _exit(1);
    }
}

static id<MTLRenderCommandEncoder> fx_clear(id<MTLCommandBuffer> command, id<MTLTexture> texture, double red) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(red, 0, 0, 1);
    return [command renderCommandEncoderWithDescriptor:pass];
}

static void fx_signal_retirement(void *context) {
    dispatch_semaphore_t retired = (__bridge_transfer dispatch_semaphore_t)context;
    dispatch_semaphore_signal(retired);
}

static VkDescriptorSet fx_allocate_set(void *context, VkDescriptorSetLayout layout) {
    return [(__bridge RDNA4CommandBuffer *)context rdna4AllocSet:layout];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        fx_require(argc == 2, "pass the pinned HLSL ffx_fsr3upscaler_autogen_reactive_pass.half0.000000.spv");
        setenv("GARNET_METALFX_BACKEND", "fsr3", 1);
        NSData *code = [NSData dataWithContentsOfFile:@(argv[1])];
        fx_require(code.length >= 20 && code.length % 4 == 0, "read the reactive shader");
        id<MTLDevice> device = [[objc_getClass("GarnetDevice") alloc] init];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandQueue> nextQueue = [device newCommandQueue];
        fx_require(queue && nextQueue && RDNA4R.ok, "open Garnet RADV");
        enum { width = 8, height = 8, rowBytes = width * sizeof(float) };
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
            width:width height:height mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> before = [device newTextureWithDescriptor:desc];
        id<MTLTexture> after = [device newTextureWithDescriptor:desc];
        desc.pixelFormat = MTLPixelFormatR32Float;
        desc.usage = MTLTextureUsageShaderWrite;
        id<MTLTexture> output = [device newTextureWithDescriptor:desc];
        id<MTLBuffer> readback = [device newBufferWithLength:height * rowBytes options:MTLResourceStorageModeShared];
        id<MTLFence> fence = [device newFence];
        RDNA4Fence *history = (RDNA4Fence *)[device newFence];
        fx_require(before && after && output && readback && fence && history, "allocate textures, buffer and fences");

        id<MTLCommandBuffer> orphaned = [nextQueue commandBuffer];
        @autoreleasepool {
            id<MTLCommandBuffer> discarded = [queue commandBuffer];
            id<MTLBlitCommandEncoder> producer = [discarded blitCommandEncoder];
            [producer updateFence:fence];
            [producer endEncoding];
            id<MTLBlitCommandEncoder> waiter = [orphaned blitCommandEncoder];
            [waiter waitForFence:fence];
            [waiter endEncoding];
        }
        dispatch_semaphore_t orphanedDone = dispatch_semaphore_create(0);
        [orphaned addCompletedHandler:^(id<MTLCommandBuffer> finished) {
            (void)finished;
            dispatch_semaphore_signal(orphanedDone);
        }];
        [orphaned commit];
        fx_require(dispatch_semaphore_wait(orphanedDone, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0,
            "discarded producer left its consumer waiting");
        fx_require(orphaned.status == MTLCommandBufferStatusError && orphaned.error,
            "consumer submitted after its producer was discarded");

        const garnet_fx_vk_host_t host = {.instance = RDNA4R.inst, .physical_device = RDNA4R.pd, .device = RDNA4R.dev,
            .get_instance_proc_addr = rdna4_gipa, .get_device_proc_addr = vkGetDeviceProcAddr};
        garnet_fsr3_kernel *kernel = NULL;
        fx_require((RDNA4R.vulkan14Paths & RDNA4G_VK14_FSR3) &&
            garnet_fsr3_kernel_create(&host, code.bytes, code.length, 0, false, &kernel) == VK_SUCCESS,
            "enable the Vulkan 1.4 FSR 3.1 path and create the reflected pipeline");
        const garnet_fsr3_shader_layout *layout = garnet_fsr3_kernel_layout(kernel);
        fx_require(layout->binding_count == 4, "unexpected reactive shader layout");

        id<MTLCommandBuffer> command = [queue commandBufferWithUnretainedReferences];
        RDNA4CommandBuffer *garnet = (RDNA4CommandBuffer *)command;
        id<MTLRenderCommandEncoder> first = fx_clear(command, before, 0);
        fx_require(first != nil, "begin first render clear");
        [first updateFence:fence afterStages:MTLRenderStageFragment];
        [first endEncoding];
        __attribute__((objc_precise_lifetime)) id<MTLRenderCommandEncoder> active = fx_clear(command, after, 0.25);
        fx_require(active != nil, "leave second render clear active");
        const GarnetFXImageBinding bindings[] = {{before, VK_FORMAT_UNDEFINED}, {after, VK_FORMAT_UNDEFINED},
                                                  {output, VK_FORMAT_R32_SFLOAT}};
        const GarnetFXImageBinding alias[] = {{output, VK_FORMAT_UNDEFINED}, {output, VK_FORMAT_R32_SFLOAT}};
        fx_require([garnet rdna4EncodeFX:alias count:2 fence:nil history:nil owner:output
            record:^VkResult(VkCommandBuffer commandBuffer, const garnet_fx_image_t *images, garnet_fx_submission_t *submission) {
                (void)commandBuffer; (void)images; (void)submission;
                return VK_SUCCESS;
            }] == VK_ERROR_INITIALIZATION_FAILED, "reject input/output alias");
        dispatch_semaphore_t retired = dispatch_semaphore_create(0);
        fx_require([garnet rdna4EncodeFX:bindings count:3 fence:fence history:history owner:output
            record:^VkResult(VkCommandBuffer vkCommand, const garnet_fx_image_t *images, garnet_fx_submission_t *submission) {
                RDNA4Buffer *uniform;
                NSUInteger offset;
                const float constants[4] = {2.0f, 0, 0, 0};
                if (![garnet rdna4Bytes:constants length:sizeof constants buffer:&uniform offset:&offset])
                    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
                garnet_fsr3_argument arguments[4] = {0};
                for (unsigned index = 0; index < layout->binding_count; ++index) {
                    const garnet_fsr3_binding *binding = &layout->bindings[index];
                    arguments[index].type = binding->type;
                    switch (binding->slot) {
                    case 0: case 1: arguments[index].image = images[binding->slot]; break;
                    case 64: arguments[index].image = images[2]; break;
                    case 129:
                        arguments[index].buffer = (VkDescriptorBufferInfo){[uniform vkBuffer], [uniform rdna4VkOffset] + offset, sizeof constants};
                        break;
                    default: return VK_ERROR_INITIALIZATION_FAILED;
                    }
                }
                const uint32_t groups[3] = {1, 1, 1};
                VkResult result = garnet_fsr3_record(kernel, vkCommand, arguments, 4, groups, fx_allocate_set, (__bridge void *)garnet);
                if (result != VK_SUCCESS) return result;
                submission->context = (__bridge_retained void *)retired;
                submission->release = fx_signal_retirement;
                return VK_SUCCESS;
            }] == VK_SUCCESS, "record HLSL through the image bridge");
        id<MTLCommandBuffer> next = [nextQueue commandBuffer];
        id<MTLBlitCommandEncoder> consumer = [next blitCommandEncoder];
        fx_require(consumer != nil, "begin consumer blit");
        [consumer waitForFence:(id<MTLFence>)history];
        [consumer copyFromTexture:output sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
            sourceSize:MTLSizeMake(width, height, 1) toBuffer:readback destinationOffset:0
            destinationBytesPerRow:rowBytes destinationBytesPerImage:height * rowBytes];
        [consumer endEncoding];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        [next addCompletedHandler:^(id<MTLCommandBuffer> finished) {
            (void)finished;
            dispatch_semaphore_signal(done);
        }];
        fx_require(dispatch_semaphore_wait(retired, DISPATCH_TIME_NOW) != 0, "recording released before GPU submission");
        [next commit];
        [command commit];
        fx_require(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC)) == 0,
            "GPU completion timed out");
        fx_require(command.status == MTLCommandBufferStatusCompleted, command.error.localizedDescription.UTF8String ?: "GPU command buffer failed");
        fx_require(next.status == MTLCommandBufferStatusCompleted, next.error.localizedDescription.UTF8String ?: "cross-queue readback failed");
        fx_require(dispatch_semaphore_wait(retired, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "recording release was not delivered");
        fx_require(dispatch_semaphore_wait(retired, DISPATCH_TIME_NOW) != 0, "recording released more than once");
        const float *pixels = readback.contents;
        for (unsigned index = 0; index < width * height; ++index)
            fx_require(fabsf(pixels[index] - 0.5f) < 1e-6f, "GPU output did not match 0.5");
        garnet_fsr3_kernel_destroy(kernel);
        puts("MetalFX bridge: render -> AMD HLSL reactive pass -> cross-queue fenced readback, 64/64 pixels");
    }
}
