/*
 * Copyright 2026 Garnet Contributors
 * SPDX-License-Identifier: MIT
 *
 * garnet_video_device.m - Vulkan Video device-sharing bridge between
 * GarnetMetal.bundle and Contents/MacOS/libgarnetvt.dylib.
 *
 * Exports garnet_metal_video_device_v2() and registers libgarnetvt VideoToolbox
 * decoders/encoders for admitted non-WindowServer, non-root processes.
 */
#include "garnet_metal_internal.h"
#include "garnet_video_device.h"
#include "garnet_video_plan.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static pthread_mutex_t g_videoQueueMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t  g_videoBridgeOnce = PTHREAD_ONCE_INIT;

static BOOL gm_video_bridge_allowed(void) {
    return gm_gate_video_bridge_allowed(rdna4_is_ws() ? true : false,
                                        (uint32_t)geteuid(),
                                        getprogname(),
                                        getenv("GARNET_VT"),
                                        getenv("GARNET_NO_VT")) ? YES : NO;
}

static VKAPI_ATTR VkResult VKAPI_CALL gm_video_queue_submit(VkQueue queue, uint32_t count,
                                                            const VkSubmitInfo *submits,
                                                            VkFence fence) {
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.queue_submit || queue == VK_NULL_HANDLE)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (queue == RDNA4R.q) {
        rdna4_qlock();
        const VkResult r = RDNA4R.coreDev.vk.queue_submit(queue, count, submits, fence);
        rdna4_qunlock();
        return r;
    }
    if (queue != RDNA4R.coreDev.video_q[0] && queue != RDNA4R.coreDev.video_q[1])
        return VK_ERROR_INITIALIZATION_FAILED;
    pthread_mutex_lock(&g_videoQueueMu);
    const VkResult r = RDNA4R.coreDev.vk.queue_submit(queue, count, submits, fence);
    pthread_mutex_unlock(&g_videoQueueMu);
    return r;
}

__attribute__((visibility("default")))
int garnet_metal_video_device_v2(VkQueueFlagBits direction, struct garnet_video_device *out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!gm_video_bridge_allowed()) return 0;

    const size_t idx = (direction == VK_QUEUE_VIDEO_DECODE_BIT_KHR) ? 0u : 1u;
    if (direction != garnet_video_directions[idx]) return 0;
    if (!rdna4_radv_open(NULL) || !RDNA4R.ok) return 0;

    VkQueue vq = RDNA4R.coreDev.video_q[idx];
    uint32_t vqfi = RDNA4R.coreDev.video_qfi[idx];
    if (vq == VK_NULL_HANDLE || vqfi == UINT32_MAX) return 0;
    if (!RDNA4R.coreDev.vk.get_instance_proc_addr ||
        !RDNA4R.coreDev.vk.get_device_proc_addr ||
        !RDNA4R.coreDev.vk.queue_submit ||
        !RDNA4R.coreDev.feats.external_memory_host) {
        return 0;
    }

    *out = (struct garnet_video_device){
        .instance = RDNA4R.inst,
        .physicalDevice = RDNA4R.pd,
        .device = RDNA4R.dev,
        .graphicsQueue = RDNA4R.q,
        .videoQueue = vq,
        .graphicsFamily = RDNA4R.qfi,
        .videoFamily = vqfi,
        .getInstanceProcAddr = RDNA4R.coreDev.vk.get_instance_proc_addr,
        .getDeviceProcAddr = RDNA4R.coreDev.vk.get_device_proc_addr,
        .submit = &gm_video_queue_submit,
        .encodeRgb = (direction == VK_QUEUE_VIDEO_ENCODE_BIT_KHR && RDNA4R.coreDev.video_encode_rgb)
                         ? VK_TRUE : VK_FALSE,
    };
    return 1;
}

static void gm_attach_video_bridge_once(void) {
    if (!gm_video_bridge_allowed()) return;
    @autoreleasepool {
        NSBundle *bundle = [NSBundle bundleForClass:[GarnetDevice class]];
        NSString *execPath = bundle.executablePath;
        if (!execPath.length) return;
        NSString *vtPath = [[execPath stringByDeletingLastPathComponent]
            stringByAppendingPathComponent:@"libgarnetvt.dylib"];
        if (!vtPath.length || access(vtPath.fileSystemRepresentation, R_OK) != 0) return;

        void *bridge = dlopen(vtPath.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!bridge) {
            RDNA4LOG_WARN("VideoToolbox bridge load failed: %s", dlerror() ?: "unknown");
            return;
        }
        garnet_vt_attach_metal_fn attach =
            (garnet_vt_attach_metal_fn)dlsym(bridge, "garnet_vt_attach_metal_v2");
        if (attach) {
            attach(&garnet_metal_video_device_v2);
        } else {
            RDNA4LOG_WARN("VideoToolbox bridge missing garnet_vt_attach_metal_v2: %s",
                          dlerror() ?: "unknown");
            dlclose(bridge);
        }
    }
}

GARNET_INTERNAL void rdna4_attach_video_bridge(void) {
    if (!gm_video_bridge_allowed()) return;
    pthread_once(&g_videoBridgeOnce, gm_attach_video_bridge_once);
}
