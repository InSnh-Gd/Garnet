#include "garnet_vt_device.h"
#include "garnet_gate.h"
#include "garnet_video_plan.h"

#include <dlfcn.h>
#include <stdatomic.h>
#include <stdlib.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static _Atomic(garnet_metal_video_device_fn) metal_device;

void garnet_vt_attach_metal_v2(garnet_metal_video_device_fn share) {
    atomic_store_explicit(&metal_device, share, memory_order_release);
#ifdef __APPLE__
    if (share) {
        garnet_vt_register_decoders_v1();
        garnet_vt_register_encoders_v1();
    }
#endif
}

void garnet_vt_close_device(struct garnet_vt_device *device) {
    if (device->destroyDevice && device->handles.device) device->destroyDevice(device->handles.device, NULL);
    if (device->destroyInstance && device->handles.instance) device->destroyInstance(device->handles.instance, NULL);
    if (device->library) dlclose(device->library);
    *device = (struct garnet_vt_device){0};
}

bool garnet_vt_radv_path(const char *bridge, char *path, size_t capacity) {
    static const char bridgeSuffix[] = "/Contents/MacOS/libgarnetvt.dylib";
    static const char radvSuffix[] = "/Contents/Resources/libvulkan_radeon.dylib";
    const size_t bytes = strlen(bridge), suffixBytes = sizeof(bridgeSuffix) - 1;
    if (bridge[0] != '/' || bytes <= suffixBytes) return false;
    const size_t prefix = bytes - suffixBytes;
    if (strcmp(bridge + prefix, bridgeSuffix) || prefix >= capacity || sizeof(radvSuffix) > capacity - prefix) return false;
    memcpy(path, bridge, prefix);
    memcpy(path + prefix, radvSuffix, sizeof(radvSuffix));
    return true;
}

#ifdef __APPLE__
static pthread_mutex_t denylist_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    struct stat file;
    char identifier[512];
    char process[PATH_MAX];
    bool allowed;
} denylist_snapshot;

static bool same_denylist(const struct stat *left, const struct stat *right) {
    return left->st_dev == right->st_dev && left->st_ino == right->st_ino &&
           left->st_size == right->st_size && left->st_uid == right->st_uid && left->st_mode == right->st_mode &&
           left->st_ctimespec.tv_sec == right->st_ctimespec.tv_sec && left->st_ctimespec.tv_nsec == right->st_ctimespec.tv_nsec &&
           left->st_mtimespec.tv_sec == right->st_mtimespec.tv_sec && left->st_mtimespec.tv_nsec == right->st_mtimespec.tv_nsec;
}

static bool denylist_allows(int cls, const char *identifier, const char *process) {
    if (rdna4g_denylist_builtin_match(identifier, process)) return false;
    const int descriptor = open(RDNA4G_DENYLIST_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (descriptor < 0) {
        const int error = errno;
        if (error == EPERM || error == EACCES) {
            struct stat current;
            pthread_mutex_lock(&denylist_lock);
            const bool allowed = denylist_snapshot.allowed && !strcmp(denylist_snapshot.identifier, identifier) &&
                                 !strcmp(denylist_snapshot.process, process) && !lstat(RDNA4G_DENYLIST_PATH, &current) &&
                                 same_denylist(&denylist_snapshot.file, &current);
            pthread_mutex_unlock(&denylist_lock);
            return allowed;
        }
        if (error != ENOENT && error != ENOTDIR) return false;
        int legacyError = 0;
        return rdna4g_denylist_eval(cls, RDNA4G_LEGACY_DENYLIST_PATH, identifier, process, &legacyError) == RDNA4G_DENY_NONE &&
               (!legacyError || legacyError == ENOENT || legacyError == ENOTDIR);
    }
    FILE *stream = fdopen(descriptor, "r");
    if (!stream) {
        close(descriptor);
        return false;
    }
    struct stat before, after, current;
    const bool allowed = !fstat(descriptor, &before) && S_ISREG(before.st_mode) && before.st_uid == 0 &&
                         !(before.st_mode & (S_IWGRP | S_IWOTH)) &&
                         rdna4g_denylist_check_stream(stream, identifier, process) == RDNA4G_DENY_NONE &&
                         !ferror(stream) && !fstat(descriptor, &after) && same_denylist(&before, &after) &&
                         !lstat(RDNA4G_DENYLIST_PATH, &current) && same_denylist(&after, &current);
    fclose(stream);
    pthread_mutex_lock(&denylist_lock);
    denylist_snapshot.allowed = allowed &&
        strlcpy(denylist_snapshot.identifier, identifier, sizeof(denylist_snapshot.identifier)) < sizeof(denylist_snapshot.identifier) &&
        strlcpy(denylist_snapshot.process, process, sizeof(denylist_snapshot.process)) < sizeof(denylist_snapshot.process);
    if (denylist_snapshot.allowed) denylist_snapshot.file = after;
    pthread_mutex_unlock(&denylist_lock);
    return allowed;
}

bool garnet_vt_video_allowed(void) {
    const char *process = getprogname();
    const int cls = rdna4g_class(process && !strcmp(process, "WindowServer"), 0);
    if (!process || rdna4g_declined_by_class(cls, geteuid()) ||
        !rdna4g_video_opt_in(cls, getenv("GARNET_VT"), getenv("GARNET_NO_VT"))) return false;
    struct stat status;
    const int primary = stat(RDNA4_KILL_FILE, &status), primaryError = errno;
    if (rdna4g_kill_state(primary, primaryError) != RDNA4G_KILL_ABSENT) return false;
    const int legacy = stat(RDNA4_LEGACY_KILL_FILE, &status), legacyError = errno;
    if (rdna4g_kill_state(legacy, legacyError) != RDNA4G_KILL_ABSENT) return false;
    char identifier[512] = {0};
    CFBundleRef main = CFBundleGetMainBundle();
    CFStringRef bundleID = main ? CFBundleGetIdentifier(main) : NULL;
    if (bundleID && !CFStringGetCString(bundleID, identifier, sizeof(identifier), kCFStringEncodingUTF8)) return false;
    return denylist_allows(cls, identifier, process);
}

static PFN_vkGetInstanceProcAddr open_bundled_radv(struct garnet_vt_device *device) {
    if (!garnet_vt_video_allowed()) return NULL;

    Dl_info ownImage;
    char path[PATH_MAX];
    if (!dladdr((const void *)&garnet_vt_attach_metal_v2, &ownImage) ||
        !garnet_vt_radv_path(ownImage.dli_fname, path, sizeof(path))) return NULL;
    device->library = dlopen(path, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    if (!device->library) return NULL;
    PFN_vkGetInstanceProcAddr proc = (PFN_vkGetInstanceProcAddr)dlsym(device->library, "vk_icdGetInstanceProcAddr");
    int (*setService)(const char *) = (int (*)(const char *))dlsym(device->library, RDNA4G_MESA_SETTER);
    if (!proc || !setService || setService(rdna4g_mesa_service_for_class(RDNA4G_CLASS_OTHER))) {
        garnet_vt_close_device(device);
        return NULL;
    }
    return proc;
}
#endif

VkResult garnet_vt_acquire_device(struct garnet_vt_device *device, garnet_metal_video_device_fn share,
                                  PFN_vkGetInstanceProcAddr proc, VkQueueFlagBits direction, bool needTransfer) {
    *device = (struct garnet_vt_device){0};
    if (direction != VK_QUEUE_VIDEO_DECODE_BIT_KHR && direction != VK_QUEUE_VIDEO_ENCODE_BIT_KHR)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    if (!share) share = atomic_load_explicit(&metal_device, memory_order_acquire);
    if (share) {
        struct garnet_video_device shared = {0};
        if (!share(direction, &shared) || !shared.device || !shared.videoQueue || !shared.submit ||
            (needTransfer && !shared.graphicsQueue)) return VK_ERROR_FEATURE_NOT_PRESENT;
        device->handles = shared;
        return VK_SUCCESS;
    }
#ifdef __APPLE__
    if (!proc) proc = open_bundled_radv(device);
#endif
    if (!proc) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkCreateInstance createInstance = (PFN_vkCreateInstance)proc(VK_NULL_HANDLE, "vkCreateInstance");
    const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Garnet Video", .apiVersion = VK_API_VERSION_1_3 };
    const VkInstanceCreateInfo instanceInfo = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    struct garnet_video_device *handles = &device->handles;
    VkResult result = createInstance ? createInstance(&instanceInfo, NULL, &handles->instance) : VK_ERROR_INITIALIZATION_FAILED;
    if (result != VK_SUCCESS) {
        garnet_vt_close_device(device);
        return result;
    }

#define InstanceProc(name) (PFN_##name)proc(handles->instance, #name)
    device->destroyInstance = InstanceProc(vkDestroyInstance);
    device->destroyDevice = InstanceProc(vkDestroyDevice);
    PFN_vkEnumeratePhysicalDevices enumerateDevices = InstanceProc(vkEnumeratePhysicalDevices);
    PFN_vkEnumerateDeviceExtensionProperties enumerateExtensions = InstanceProc(vkEnumerateDeviceExtensionProperties);
    PFN_vkGetPhysicalDeviceQueueFamilyProperties queryFamilies = InstanceProc(vkGetPhysicalDeviceQueueFamilyProperties);
    PFN_vkGetPhysicalDeviceFeatures2 queryFeatures = InstanceProc(vkGetPhysicalDeviceFeatures2);
    PFN_vkCreateDevice createDevice = InstanceProc(vkCreateDevice);
    handles->getDeviceProcAddr = InstanceProc(vkGetDeviceProcAddr);
#undef InstanceProc
    handles->getInstanceProcAddr = proc;
    VkQueueFamilyProperties *families = NULL;
    VkExtensionProperties *extensions = NULL;
    result = VK_ERROR_INITIALIZATION_FAILED;
    if (!device->destroyDevice || !enumerateDevices || !enumerateExtensions || !queryFamilies || !queryFeatures ||
        !createDevice || !handles->getDeviceProcAddr) goto done;

    uint32_t physicalCount = 1;
    if (enumerateDevices(handles->instance, &physicalCount, &handles->physicalDevice) != VK_SUCCESS || !physicalCount)
        goto done;
    const VkPhysicalDevice physical = handles->physicalDevice;
    uint32_t extensionCount = 0, familyCount = 0;
    if (enumerateExtensions(physical, NULL, &extensionCount, NULL) != VK_SUCCESS || !extensionCount) goto done;
    queryFamilies(physical, &familyCount, NULL);
    if (!familyCount) goto done;
    extensions = calloc(extensionCount, sizeof(*extensions));
    families = calloc(familyCount, sizeof(*families));
    if (!extensions || !families) {
        result = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto done;
    }
    result = enumerateExtensions(physical, NULL, &extensionCount, extensions);
    if (result != VK_SUCCESS) goto done;
    queryFamilies(physical, &familyCount, families);

    result = VK_ERROR_FEATURE_NOT_PRESENT;
    if (!garnet_video_has_extension(extensions, extensionCount, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) goto done;
    struct garnet_video_plan plan;
    garnet_video_plan_init(&plan, physical, queryFeatures, extensions, extensionCount, families, familyCount);
    handles->videoFamily = plan.family[direction == VK_QUEUE_VIDEO_ENCODE_BIT_KHR];
    if (handles->videoFamily == UINT32_MAX) goto done;

    handles->graphicsFamily = UINT32_MAX;
    if (needTransfer) {
        for (uint32_t family = 0; family < familyCount; ++family) {
            const VkQueueFlags flags = families[family].queueFlags;
            if (family != handles->videoFamily && families[family].queueCount &&
                !(flags & VK_QUEUE_GRAPHICS_BIT) && (flags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT))) {
                handles->graphicsFamily = family;
                break;
            }
        }
        if (handles->graphicsFamily == UINT32_MAX) goto done;
    }

    VkPhysicalDeviceVulkan13Features supported13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features supported12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &supported13 };
    VkPhysicalDeviceFeatures2 supported = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &supported12 };
    queryFeatures(physical, &supported);
    const bool encode = direction == VK_QUEUE_VIDEO_ENCODE_BIT_KHR;
    if (!supported12.timelineSemaphore || !supported13.synchronization2 || (encode && !supported12.hostQueryReset)) goto done;

    VkPhysicalDeviceVulkan13Features enable13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    const VkPhysicalDeviceVulkan12Features enable12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &enable13, .timelineSemaphore = VK_TRUE, .hostQueryReset = encode };
    garnet_video_plan_enable(&plan, &enable13);
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queues[] = {
        { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = handles->videoFamily,
          .queueCount = 1, .pQueuePriorities = &priority },
        { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = handles->graphicsFamily,
          .queueCount = 1, .pQueuePriorities = &priority },
    };
    const char *enableExtensions[1 + sizeof(plan.extensions) / sizeof(plan.extensions[0])] = {
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
    };
    for (uint32_t index = 0; index < plan.extensionCount; ++index)
        enableExtensions[index + 1] = plan.extensions[index];
    const VkDeviceCreateInfo deviceInfo = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &enable12,
        .queueCreateInfoCount = needTransfer ? 2u : 1u, .pQueueCreateInfos = queues,
        .enabledExtensionCount = plan.extensionCount + 1, .ppEnabledExtensionNames = enableExtensions };
    result = createDevice(physical, &deviceInfo, NULL, &handles->device);
    if (result != VK_SUCCESS) goto done;
    handles->encodeRgb = direction == VK_QUEUE_VIDEO_ENCODE_BIT_KHR && plan.rgbEncode.videoEncodeRgbConversion;
    PFN_vkGetDeviceQueue getQueue = (PFN_vkGetDeviceQueue)handles->getDeviceProcAddr(handles->device, "vkGetDeviceQueue");
    handles->submit = (PFN_vkQueueSubmit)handles->getDeviceProcAddr(handles->device, "vkQueueSubmit");
    if (!getQueue || !handles->submit) {
        result = VK_ERROR_INITIALIZATION_FAILED;
        goto done;
    }
    getQueue(handles->device, handles->videoFamily, 0, &handles->videoQueue);
    if (needTransfer) getQueue(handles->device, handles->graphicsFamily, 0, &handles->graphicsQueue);

done:
    free(families);
    free(extensions);
    if (result != VK_SUCCESS) garnet_vt_close_device(device);
    return result;
}
