// garnet_device.m - GarnetMetal modular compilation unit.
#if !defined(GARNET_INTERNAL) && !defined(GARNET_METAL_MODULAR_BUILD)
#define GARNET_INTERNAL static
#endif
#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif
#include "garnet_ca_sw_compat.h"
#include "garnet_coredisplay_compat.h"
#include "garnet_census.h"
#include "garnet_arguments_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_io_internal.h"
#include "garnet_mesh_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_sparse_internal.h"
#include "garnet_heapalloc.h"
#include "garnet_system_profile.h"
#include "garnet_gl_surface_pure.h"
#include "garnet_msl_cache.h"
#if __has_include(<Metal/MTL4MachineLearningPipeline.h>) && __has_include(<Metal/MTL4MachineLearningCommandEncoder.h>)
#include "garnet_mtl4_ml.h"
#endif

@interface MTLIOAccelDevice (GarnetLibrarySuper)
- (nullable id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(nullable MTLCompileOptions *)options error:(NSError **)error;
- (nullable id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error;
- (nullable id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error;
@end

@interface GarnetGLDrawable : NSObject {
    uint32_t _sid;
}
@end

@interface GarnetGLDrawable (GarnetInternalMethods)
- (int)setDrawableSurface:(unsigned)surface mode:(unsigned long long)mode
           colorDepthMode:(unsigned)depth face:(unsigned)face level:(unsigned)level
                 volatile:(unsigned)vol fixedSource:(unsigned)fixed
             scaleOptions:(unsigned)scale scaledWidth:(unsigned)w scaledHeight:(unsigned)h;
- (IOSurfaceRef)lookupIOSurfaceAtIndex:(unsigned long long)i;
- (unsigned)width;
- (unsigned)height;
- (unsigned)surfaceWidth;
- (unsigned)surfaceHeight;
- (int)clearDrawable;
- (int)setSwapInterval:(int)interval limit:(int)limit;
- (int)setSwapRectX:(unsigned)x y:(unsigned)y w:(unsigned)w h:(unsigned)h;
- (unsigned long long)windowMode;
- (int)signalSharedEvent:(id)e value:(unsigned long long)v operation:(unsigned long long)op;
@end

#import <IOSurface/IOSurface.h>

#if defined(__x86_64__)
#import <mach-o/dyld.h>
#import <mach-o/getsect.h>
#endif

static pthread_mutex_t rdna4_gl_mu = PTHREAD_MUTEX_INITIALIZER;
static rdna4gl_table rdna4_gl_surfaces;

static void rdna4gl_drain_queues(void) {
    rdna4_schedule_drain_all();
    if (!RDNA4R.ok || !RDNA4R.dev || !rdna4_vkQueueWaitIdle) return;
    if (RDNA4R.q) {
        rdna4_qlock();
        (void)rdna4_vkQueueWaitIdle(RDNA4R.q);
        pthread_mutex_unlock(&RDNA4R.qlock);
    }
    if (RDNA4R.asyncComputeOn && RDNA4R.computeQ) {
        rdna4_compute_qlock();
        (void)rdna4_vkQueueWaitIdle(RDNA4R.computeQ);
        pthread_mutex_unlock(&RDNA4R.computeQlock);
    }
}

#if defined(__x86_64__)
typedef kern_return_t (*rdna4gl_create_fn)(io_service_t, uint32_t, uint32_t, uint64_t *);
typedef kern_return_t (*rdna4gl_destroy_fn)(uint64_t);
typedef kern_return_t (*rdna4gl_control_fn)(uint64_t, uint32_t, uint32_t, uint32_t *);
typedef kern_return_t (*rdna4gl_shape_fn)(uint64_t, const void *, uint32_t, uint32_t);
typedef kern_return_t (*rdna4gl_scale_fn)(uint64_t, uint32_t, const void *);
typedef kern_return_t (*rdna4gl_wait_fn)(uint64_t);

static _Atomic(rdna4gl_create_fn) rdna4gl_original_create;
static _Atomic(rdna4gl_destroy_fn) rdna4gl_original_destroy;
static _Atomic(rdna4gl_control_fn) rdna4gl_original_control;
static _Atomic(rdna4gl_shape_fn) rdna4gl_original_shape;
static _Atomic(rdna4gl_scale_fn) rdna4gl_original_scale;
static _Atomic(rdna4gl_wait_fn) rdna4gl_original_wait;

static kern_return_t rdna4gl_create_surface(io_service_t accel, uint32_t sid, uint32_t options, uint64_t *out) {
    if (!IOObjectConformsTo(accel, "GarnetAccelerator")) {
        rdna4gl_create_fn original = atomic_load_explicit(&rdna4gl_original_create, memory_order_acquire);
        return original ? original(accel, sid, options, out) : kIOReturnBadArgument;
    }
    (void)options;
    pthread_mutex_lock(&rdna4_gl_mu);
    const int created = rdna4gl_create(&rdna4_gl_surfaces, sid, out);
    pthread_mutex_unlock(&rdna4_gl_mu);
    return created ? KERN_SUCCESS : kIOReturnNoResources;
}

static kern_return_t rdna4gl_destroy_surface(uint64_t connect) {
    if (!rdna4gl_is_connect(connect)) {
        rdna4gl_destroy_fn original = atomic_load_explicit(&rdna4gl_original_destroy, memory_order_acquire);
        return original ? original(connect) : kIOReturnBadArgument;
    }
    void *retired[RDNA4GL_NUM_BUFFERS];
    unsigned count = 0;
    pthread_mutex_lock(&rdna4_gl_mu);
    (void)rdna4gl_destroy(&rdna4_gl_surfaces, connect, retired, &count);
    pthread_mutex_unlock(&rdna4_gl_mu);
    for (unsigned i = 0; i < count; ++i) CFRelease((CFTypeRef)retired[i]);
    return KERN_SUCCESS;
}

static bool rdna4gl_ensure_buffers_locked(rdna4gl_slot *slot, void **retired, unsigned *retiredCount);

static kern_return_t rdna4gl_surface_control(uint64_t connect, uint32_t cmd, uint32_t arg, uint32_t *out) {
    if (!rdna4gl_is_connect(connect)) {
        rdna4gl_control_fn original = atomic_load_explicit(&rdna4gl_original_control, memory_order_acquire);
        return original ? original(connect, cmd, arg, out) : kIOReturnBadArgument;
    }
    if (out) *out = 0;
    void *retired[RDNA4GL_NUM_BUFFERS];
    unsigned retiredCount = 0;
    IOSurfaceRef surface = NULL;
    pthread_mutex_lock(&rdna4_gl_mu);
    if (cmd == RDNA4GL_CTRL_GET_BUFFER) {
        rdna4gl_slot *slot = rdna4gl_find_by_connect(&rdna4_gl_surfaces, connect);
        (void)rdna4gl_ensure_buffers_locked(slot, retired, &retiredCount);
    }
    void *buffer = rdna4gl_control_buffer(&rdna4_gl_surfaces, connect, cmd, arg);
    if (buffer) surface = (IOSurfaceRef)CFRetain((CFTypeRef)buffer);
    pthread_mutex_unlock(&rdna4_gl_mu);
    for (unsigned i = 0; i < retiredCount; ++i) CFRelease((CFTypeRef)retired[i]);
    if (surface) {
        mach_port_t port = IOSurfaceCreateMachPort(surface);
        if (out) *out = port;
        else if (port != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), port);
        CFRelease(surface);
    }
    return KERN_SUCCESS;
}

static kern_return_t rdna4gl_surface_set_shape(uint64_t connect, const void *region, uint32_t options, uint32_t index) {
    if (!rdna4gl_is_connect(connect)) {
        rdna4gl_shape_fn original = atomic_load_explicit(&rdna4gl_original_shape, memory_order_acquire);
        return original ? original(connect, region, options, index) : kIOReturnBadArgument;
    }
    (void)options;
    (void)index;
    void *retired[RDNA4GL_NUM_BUFFERS];
    unsigned count = 0;
    pthread_mutex_lock(&rdna4_gl_mu);
    (void)rdna4gl_set_shape(&rdna4_gl_surfaces, connect, region, region ? 12u : 0u, retired, &count);
    pthread_mutex_unlock(&rdna4_gl_mu);
    for (unsigned i = 0; i < count; ++i) CFRelease((CFTypeRef)retired[i]);
    return KERN_SUCCESS;
}

static kern_return_t rdna4gl_set_scale(uint64_t connect, uint32_t options, const void *scale) {
    if (!rdna4gl_is_connect(connect)) {
        rdna4gl_scale_fn original = atomic_load_explicit(&rdna4gl_original_scale, memory_order_acquire);
        return original ? original(connect, options, scale) : kIOReturnBadArgument;
    }
    return KERN_SUCCESS;
}

static kern_return_t rdna4gl_wait_surface(uint64_t connect) {
    if (!rdna4gl_is_connect(connect)) {
        rdna4gl_wait_fn original = atomic_load_explicit(&rdna4gl_original_wait, memory_order_acquire);
        return original ? original(connect) : kIOReturnBadArgument;
    }
    rdna4gl_drain_queues();
    return KERN_SUCCESS;
}

static bool rdna4gl_writable_slot(uintptr_t slot, vm_prot_t *old_protection, mach_port_t *object) {
    mach_vm_address_t address = slot;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t regionObject = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64,
                       (vm_region_info_t)&info, &count, &regionObject) != KERN_SUCCESS ||
        slot < address || sizeof(uintptr_t) > address + size - slot || !(info.protection & VM_PROT_READ)) {
        if (regionObject != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), regionObject);
        return false;
    }
    *old_protection = info.protection;
    *object = regionObject;
    return true;
}

static bool rdna4gl_patch_import(const struct mach_header_64 *header, void *original, void *replacement) {
    unsigned long sectionSize = 0;
    const uint8_t *stubs = (const uint8_t *)getsectiondata(header, "__TEXT", "__stubs", &sectionSize);
    if (!stubs) return false;
    for (unsigned long offset = 0; offset + 6u <= sectionSize; offset += 6u) {
        if (stubs[offset] != 0xffu || stubs[offset + 1u] != 0x25u) continue;
        int32_t displacement;
        memcpy(&displacement, stubs + offset + 2u, sizeof(displacement));
        const uintptr_t slot = (uintptr_t)(stubs + offset + 6u + displacement);
        vm_prot_t oldProtection;
        mach_port_t object = MACH_PORT_NULL;
        if (!rdna4gl_writable_slot(slot, &oldProtection, &object)) continue;
        uintptr_t current;
        memcpy(&current, (const void *)slot, sizeof(current));
        if ((void *)current != original) {
            if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
            continue;
        }
        const vm_size_t pageSize = (vm_size_t)getpagesize();
        const mach_vm_address_t page = slot & ~((mach_vm_address_t)pageSize - 1u);
        if (mach_vm_protect(mach_task_self(), page, pageSize, FALSE,
                            VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) == KERN_SUCCESS) {
            uintptr_t value = (uintptr_t)replacement;
            __atomic_store_n((uintptr_t *)slot, value, __ATOMIC_RELEASE);
            (void)mach_vm_protect(mach_task_self(), page, pageSize, FALSE, oldProtection);
            if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
            return true;
        }
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        return false;
    }
    return false;
}
#endif

static void rdna4_gl_surfaces_install(void) {
#if !defined(__x86_64__)
    return;
#else
    static pthread_mutex_t installMutex = PTHREAD_MUTEX_INITIALIZER;
    static bool attempted = false;
    if (rdna4_is_ws()) return;
    pthread_mutex_lock(&installMutex);
    if (attempted) {
        pthread_mutex_unlock(&installMutex);
        return;
    }
    const struct mach_header_64 *skyLight = NULL;
    bool rendererFound = false;
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        if (strstr(name, "/SkyLight.framework/")) skyLight = (const struct mach_header_64 *)_dyld_get_image_header(i);
        if (strstr(name, "AppleMetalOpenGLRenderer") || strstr(name, "OpenGL.framework/Versions/A")) rendererFound = true;
    }
    if (!skyLight || !rendererFound) {
        pthread_mutex_unlock(&installMutex);
        return;
    }
    static const char *const names[] = { "IOAccelDestroySurface", "IOAccelSurfaceControl",
        "IOAccelSetSurfaceFramebufferShape", "IOAccelSetSurfaceScale", "IOAccelWaitForSurface",
        "IOAccelCreateSurface" };
    void *const replacements[] = { (void *)rdna4gl_destroy_surface, (void *)rdna4gl_surface_control,
        (void *)rdna4gl_surface_set_shape, (void *)rdna4gl_set_scale, (void *)rdna4gl_wait_surface,
        (void *)rdna4gl_create_surface };
    void *originals[6];
    for (unsigned i = 0; i < 6u; ++i) originals[i] = dlsym(RTLD_DEFAULT, names[i]);
    atomic_store_explicit(&rdna4gl_original_destroy, (rdna4gl_destroy_fn)originals[0], memory_order_release);
    atomic_store_explicit(&rdna4gl_original_control, (rdna4gl_control_fn)originals[1], memory_order_release);
    atomic_store_explicit(&rdna4gl_original_shape, (rdna4gl_shape_fn)originals[2], memory_order_release);
    atomic_store_explicit(&rdna4gl_original_scale, (rdna4gl_scale_fn)originals[3], memory_order_release);
    atomic_store_explicit(&rdna4gl_original_wait, (rdna4gl_wait_fn)originals[4], memory_order_release);
    atomic_store_explicit(&rdna4gl_original_create, (rdna4gl_create_fn)originals[5], memory_order_release);
    attempted = true;
    for (unsigned i = 0; i < 5u; ++i) {
        if (!originals[i] || !rdna4gl_patch_import(skyLight, originals[i], replacements[i])) break;
        if (i == 4u && originals[5]) (void)rdna4gl_patch_import(skyLight, originals[5], replacements[5]);
    }
    pthread_mutex_unlock(&installMutex);
#endif
}

static bool rdna4gl_ensure_buffers_locked(rdna4gl_slot *slot, void **retired, unsigned *retiredCount) {
    if (!slot || !slot->active || !slot->width || !slot->height) return false;
    if (!rdna4gl_needs_buffer(slot, 0u) && !rdna4gl_needs_buffer(slot, 1u)) return true;
    const size_t rowBytes = ((size_t)slot->width * 4u + 63u) & ~(size_t)63u;
    NSDictionary *properties = @{
        (id)kIOSurfaceWidth: @(slot->width),
        (id)kIOSurfaceHeight: @(slot->height),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @(0x42475241u),
        (id)kIOSurfaceBytesPerRow: @(rowBytes),
        (id)kIOSurfaceAllocSize: @(rowBytes * slot->height),
    };
    IOSurfaceRef first = IOSurfaceCreate((CFDictionaryRef)properties);
    IOSurfaceRef second = first ? IOSurfaceCreate((CFDictionaryRef)properties) : NULL;
    if (!first || !second) {
        if (first) CFRelease(first);
        if (second) CFRelease(second);
        return false;
    }
    rdna4gl_install_buffers(slot, first, second, retired, retiredCount);
    return true;
}

@implementation GarnetGLDrawable
- (int)setDrawableSurface:(unsigned)surface mode:(unsigned long long)mode
           colorDepthMode:(unsigned)depth face:(unsigned)face level:(unsigned)level
                 volatile:(unsigned)vol fixedSource:(unsigned)fixed
             scaleOptions:(unsigned)scale scaledWidth:(unsigned)w scaledHeight:(unsigned)h {
    (void)mode; (void)depth; (void)face; (void)level; (void)vol; (void)fixed; (void)scale; (void)w; (void)h;
    _sid = surface;
    return 0;
}
- (IOSurfaceRef)lookupIOSurfaceAtIndex:(unsigned long long)i {
    if (i >= RDNA4GL_NUM_BUFFERS) return NULL;
    IOSurfaceRef result = NULL;
    void *retired[RDNA4GL_NUM_BUFFERS];
    unsigned count = 0;
    pthread_mutex_lock(&rdna4_gl_mu);
    rdna4gl_slot *slot = rdna4gl_find_by_sid(&rdna4_gl_surfaces, _sid);
    if (rdna4gl_ensure_buffers_locked(slot, retired, &count))
        result = (IOSurfaceRef)CFRetain((CFTypeRef)slot->buffers[i]);
    pthread_mutex_unlock(&rdna4_gl_mu);
    for (unsigned j = 0; j < count; ++j) CFRelease((CFTypeRef)retired[j]);
    return result;
}
- (unsigned)width {
    pthread_mutex_lock(&rdna4_gl_mu);
    const rdna4gl_slot *slot = rdna4gl_find_by_sid(&rdna4_gl_surfaces, _sid);
    const unsigned value = slot ? slot->width : 0u;
    pthread_mutex_unlock(&rdna4_gl_mu);
    return value;
}
- (unsigned)height {
    pthread_mutex_lock(&rdna4_gl_mu);
    const rdna4gl_slot *slot = rdna4gl_find_by_sid(&rdna4_gl_surfaces, _sid);
    const unsigned value = slot ? slot->height : 0u;
    pthread_mutex_unlock(&rdna4_gl_mu);
    return value;
}
- (unsigned)surfaceWidth { return [self width]; }
- (unsigned)surfaceHeight { return [self height]; }
- (int)clearDrawable { _sid = 0; return 0; }
- (int)setSwapInterval:(int)interval limit:(int)limit { (void)interval; (void)limit; return 0; }
- (int)setSwapRectX:(unsigned)x y:(unsigned)y w:(unsigned)w h:(unsigned)h { (void)x; (void)y; (void)w; (void)h; return 0; }
- (unsigned long long)windowMode { return 0; }
- (int)signalSharedEvent:(id)e value:(unsigned long long)v operation:(unsigned long long)op {
    (void)op;
    rdna4gl_drain_queues();
    if (e && [e respondsToSelector:@selector(setSignaledValue:)]) [(id<MTLSharedEvent>)e setSignaledValue:v];
    return 0;
}
RDNA4_DNR(GarnetGLDrawable)
@end

@implementation RDNA4CommandBuffer (Encoders)
- (id)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
    [self rdna4EnsureGfxSegment];
    (void)[self vk];
    RDNA4LOGR("cb renderCommandEncoderWithDescriptor:");
    return [self rdna4TrackFXEncoder:[[RDNA4RenderEncoder alloc] initWithCommandBuffer:self descriptor:d]];
}
- (id)blitCommandEncoder {
    [self rdna4PrepareBlitSegment];
    RDNA4LOGR("cb blitCommandEncoder");
    return [self rdna4TrackFXEncoder:[[RDNA4BlitEncoder alloc] initWithCommandBuffer:self blit:0]];
}
- (id)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)d {
    [self rdna4PrepareBlitSegment];
    RDNA4LOGR("cb blitCommandEncoderWithDescriptor:");
    return [self rdna4TrackFXEncoder:[[RDNA4BlitEncoder alloc] initWithCommandBuffer:self descriptor:d]];
}
- (id)computeCommandEncoder {
    if (![self rdna4TrySwitchToComputeQueue]) (void)[self vk];
    RDNA4LOGR("cb computeCommandEncoder");
    return [self rdna4TrackFXEncoder:[[RDNA4ComputeEncoder alloc] initWithCommandBuffer:self compute:0]];
}
- (id)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)d {
    if (![self rdna4TrySwitchToComputeQueue]) (void)[self vk];
    RDNA4LOGR("cb computeCommandEncoderWithDescriptor:");
    return [self rdna4TrackFXEncoder:[[RDNA4ComputeEncoder alloc] initWithCommandBuffer:self descriptor:d]];
}
- (id)computeCommandEncoderWithDispatchType:(NSUInteger)t {
    if (![self rdna4TrySwitchToComputeQueue]) (void)[self vk];
    RDNA4LOGR("cb computeCommandEncoderWithDispatchType:%lu", (unsigned long)t);
    return [self rdna4TrackFXEncoder:[[RDNA4ComputeEncoder alloc] initWithCommandBuffer:self dispatchType:t]];
}
- (id)resourceStateCommandEncoder {
    [self rdna4EnsureGfxSegment];
    return [self rdna4TrackFXEncoder:rdna4_cb_new_resource_state_encoder(self, nil)];
}
- (id)resourceStateCommandEncoderWithDescriptor:(id)d {
    [self rdna4EnsureGfxSegment];
    return [self rdna4TrackFXEncoder:rdna4_cb_new_resource_state_encoder(self, d)];
}
- (id)accelerationStructureCommandEncoder {
    if (![self rdna4TrySwitchToComputeQueue]) (void)[self vk];
    RDNA4LOGR("cb accelerationStructureCommandEncoder");
    return [self rdna4TrackFXEncoder:[[GarnetAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:self descriptor:nil]];
}
- (id)accelerationStructureCommandEncoderWithDescriptor:(id)d {
    if (![self rdna4TrySwitchToComputeQueue]) (void)[self vk];
    RDNA4LOGR("cb accelerationStructureCommandEncoderWithDescriptor:");
    return [self rdna4TrackFXEncoder:[[GarnetAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:self descriptor:d]];
}
@end

// MTLGPUFamily values: garnet_gate.h (RDNA4G_FAMILY_*, rdna4g_supports_family).

GARNET_INTERNAL NSData *rdna4_function_reflection_data(id function) {
    SEL selector = sel_registerName("reflectionData");
    id data = [function respondsToSelector:selector] ? ((id (*)(id, SEL))objc_msgSend)(function, selector) : nil;
    return [data isKindOfClass:NSData.class] && [data length] ? data : nil;
}

static void rdna4_msl_retain_cb(uintptr_t handle, void *ctx) {
    (void)ctx;
    if (handle) CFRetain((CFTypeRef)(void *)handle);
}

static void rdna4_msl_release_cb(uintptr_t handle, void *ctx) {
    (void)ctx;
    if (handle) CFRelease((CFTypeRef)(void *)handle);
}

static garnet_msl_cache_t *rdna4_msl_cache(void) {
    static garnet_msl_cache_t cache;
    static int ready;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        ready = garnet_msl_cache_init(&cache, GARNET_MSL_MEM_CAP_DEFAULT,
                                      rdna4_msl_retain_cb, rdna4_msl_release_cb, NULL);
    });
    return ready ? &cache : NULL;
}

static const char *rdna4_msl_os_version(void) {
    static char buf[64];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        size_t len = sizeof(buf) - 1u;
        if (sysctlbyname("kern.osversion", buf, &len, NULL, 0) != 0 || !buf[0]) {
            strlcpy(buf, "unknown", sizeof(buf));
        } else {
            buf[sizeof(buf) - 1u] = '\0';
        }
    });
    return buf;
}

static const char *rdna4_msl_user_cache_dir(void) {
    static char buf[1024];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
#ifdef _CS_DARWIN_USER_CACHE_DIR
        size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, buf, sizeof(buf));
        if (n == 0u || n >= sizeof(buf)) buf[0] = '\0';
#else
        buf[0] = '\0';
#endif
    });
    return buf;
}

static BOOL rdna4_msl_build_key(GarnetDevice *dev, NSString *source, MTLCompileOptions *options, char outKey[65]) {
    if (!source || !outKey) return NO;
    const char *srcUtf8 = source.UTF8String;
    if (!srcUtf8) return NO;
    const size_t srcLen = strlen(srcUtf8);

    garnet_msl_options_t opt;
    memset(&opt, 0, sizeof(opt));
    opt.fast_math_enabled = 1u;
    opt.os_version = rdna4_msl_os_version();
#if defined(__x86_64__)
    opt.arch_tag = "x86_64";
#elif defined(__aarch64__)
    opt.arch_tag = "arm64";
#else
    opt.arch_tag = "unknown";
#endif
    char devTag[64];
    snprintf(devTag, sizeof(devTag), "reg:%llu", (unsigned long long)[dev registryID]);
    opt.device_tag = devTag;

    __attribute__((objc_precise_lifetime)) NSString *installName = nil;
    __attribute__((objc_precise_lifetime)) NSMutableArray<NSString *> *macroStrings = nil;
    garnet_msl_macro_t stackMacros[32];
    garnet_msl_macro_t *macros = NULL;
    size_t nmacros = 0u;

    if (options) {
        opt.language_version = (uint64_t)options.languageVersion;
        SEL sFastMath = sel_registerName("fastMathEnabled");
        if ([options respondsToSelector:sFastMath])
            opt.fast_math_enabled = ((BOOL (*)(id, SEL))objc_msgSend)(options, sFastMath) ? 1u : 0u;
        SEL sMathMode = sel_registerName("mathMode");
        if ([options respondsToSelector:sMathMode])
            opt.math_mode = (uint32_t)((NSInteger (*)(id, SEL))objc_msgSend)(options, sMathMode);
        SEL sMathFp = sel_registerName("mathFloatingPointFunctions");
        if ([options respondsToSelector:sMathFp])
            opt.math_floating_point_functions = (uint32_t)((NSInteger (*)(id, SEL))objc_msgSend)(options, sMathFp);
        SEL sPresInv = sel_registerName("preserveInvariance");
        if ([options respondsToSelector:sPresInv])
            opt.preserve_invariance = ((BOOL (*)(id, SEL))objc_msgSend)(options, sPresInv) ? 1u : 0u;
        SEL sLibType = sel_registerName("libraryType");
        if ([options respondsToSelector:sLibType])
            opt.library_type = (uint32_t)((NSInteger (*)(id, SEL))objc_msgSend)(options, sLibType);
        SEL sOptLevel = sel_registerName("optimizationLevel");
        if ([options respondsToSelector:sOptLevel])
            opt.optimization_level = (uint32_t)((NSInteger (*)(id, SEL))objc_msgSend)(options, sOptLevel);
        SEL sAllowUndef = sel_registerName("allowReferencingUndefinedSymbols");
        if ([options respondsToSelector:sAllowUndef])
            opt.allow_referencing_undefined_symbols = ((BOOL (*)(id, SEL))objc_msgSend)(options, sAllowUndef) ? 1u : 0u;
        SEL sEnableLog = sel_registerName("enableLogging");
        if ([options respondsToSelector:sEnableLog])
            opt.enable_logging = ((BOOL (*)(id, SEL))objc_msgSend)(options, sEnableLog) ? 1u : 0u;
        SEL sMaxThreads = sel_registerName("maxTotalThreadsPerThreadgroup");
        if ([options respondsToSelector:sMaxThreads])
            opt.max_total_threads_per_threadgroup = (uint64_t)((NSUInteger (*)(id, SEL))objc_msgSend)(options, sMaxThreads);
        SEL sInstallName = sel_registerName("installName");
        if ([options respondsToSelector:sInstallName]) {
            id val = ((id (*)(id, SEL))objc_msgSend)(options, sInstallName);
            if ([val isKindOfClass:NSString.class]) {
                installName = (NSString *)val;
                opt.install_name = installName.UTF8String;
            }
        }
        NSDictionary<NSString *, NSObject *> *pm = options.preprocessorMacros;
        if (pm.count > 0u) {
            nmacros = (size_t)pm.count;
            macroStrings = [NSMutableArray arrayWithCapacity:pm.count * 2u];
            macros = (nmacros <= 32u) ? stackMacros : (garnet_msl_macro_t *)calloc(nmacros, sizeof(*macros));
            if (!macros) return NO;
            size_t idx = 0u;
            for (id k in pm) {
                if (idx >= nmacros) break;
                NSString *ks = [k description] ?: @"";
                NSString *vs = [pm[k] description] ?: @"";
                [macroStrings addObject:ks];
                [macroStrings addObject:vs];
                macros[idx].key = ks.UTF8String ?: "";
                macros[idx].value = vs.UTF8String ?: "";
                idx++;
            }
            nmacros = idx;
        }
    }

    const int ok = garnet_msl_compute_key(srcUtf8, srcLen, &opt, macros, nmacros, outKey);
    if (macros && macros != stackMacros) free(macros);
    (void)macroStrings;
    (void)installName;
    return ok ? YES : NO;
}

static void rdna4_msl_try_disk_save(id<MTLLibrary> lib, const char keyHex[65]) {
    if (!lib || !keyHex || garnet_msl_disk_cache_disabled(getenv("GARNET_NO_DISK_CACHE"))) return;
    const char *baseDir = rdna4_msl_user_cache_dir();
    if (!baseDir || !baseDir[0]) return;
    SEL bitcodeSel = sel_registerName("bitcodeData");
    if (![lib respondsToSelector:bitcodeSel]) return;
    id raw = ((id (*)(id, SEL))objc_msgSend)(lib, bitcodeSel);
    if (![raw isKindOfClass:NSData.class]) return;
    NSData *data = (NSData *)raw;
    if (data.length < 4u || data.length > GARNET_MSL_DISK_MAX_BYTES) return;
    if (memcmp(data.bytes, "MTLB", 4u) != 0) return;
    NSData *snap = [data copy];
    NSString *keyStr = [NSString stringWithUTF8String:keyHex];
    const char *osver = rdna4_msl_os_version();
    static dispatch_queue_t diskQ;
    static dispatch_once_t diskQOnce;
    dispatch_once(&diskQOnce, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        diskQ = dispatch_queue_create("org.garnet.msl-air-disk", attr);
    });
    dispatch_async(diskQ, ^{
        @autoreleasepool {
            (void)garnet_msl_disk_write_entry(baseDir, osver, keyStr.UTF8String, snap.bytes, snap.length);
        }
    });
}

static void rdna4_speculative_prewarm_library(id<MTLLibrary> lib) {
    if (!lib || rdna4_is_ws() || !rdna4x_active() || !RDNA4R.ok) return;
    if (garnet_async_prewarm_disabled_env(getenv("GARNET_ASYNC_PREWARM"))) return;
    static dispatch_queue_t prewarmQ;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        prewarmQ = dispatch_queue_create("org.garnet.library-prewarm", attr);
    });
    dispatch_async(prewarmQ, ^{
        @autoreleasepool {
            if (!RDNA4R.ok || !rdna4x_active()) return;
            NSArray<NSString *> *names = [lib functionNames];
            if (!names.count || names.count > 64u) return;
            const NSUInteger limit = MIN(names.count, (NSUInteger)8u);
            for (NSUInteger i = 0u; i < limit; i++) {
                id<MTLFunction> fn = [lib newFunctionWithName:names[i]];
                if (!fn) continue;
                if ([fn respondsToSelector:@selector(functionConstantsDictionary)] &&
                    fn.functionConstantsDictionary.count > 0u)
                    continue;
                const char *role = NULL;
                switch (fn.functionType) {
                case MTLFunctionTypeVertex: role = "vertex"; break;
                case MTLFunctionTypeFragment: role = "fragment"; break;
                case MTLFunctionTypeKernel: role = "kernel"; break;
                default: break;
                }
                if (!role) continue;
                if (rdna4_spv_lookup_raw(fn, role, 0u, NULL, NULL, NULL, NULL) != nil) continue;
                (void)rdna4x_translate_fn_with_samples_out(fn, role, rdna4_now() + 250000000ull, 0u, NULL, NULL, NULL);
            }
        }
    });
}

@implementation GarnetDevice

- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error {
    if (!source) return [super newLibraryWithSource:source options:options error:error];
    garnet_msl_cache_t *cache = rdna4_msl_cache();
    char keyHex[65];
    if (!cache || !rdna4_msl_build_key(self, source, options, keyHex))
        return [super newLibraryWithSource:source options:options error:error];

    uintptr_t hitHandle = 0;
    const garnet_msl_acquire_t acq = garnet_msl_cache_acquire(cache, keyHex, &hitHandle);
    if (acq == GARNET_MSL_ACQUIRE_HIT && hitHandle) {
        if (error) *error = nil;
        return (__bridge_transfer id<MTLLibrary>)(void *)hitHandle;
    }
    if (acq == GARNET_MSL_ACQUIRE_FAILED) {
        return [super newLibraryWithSource:source options:options error:error];
    }

    id<MTLLibrary> lib = nil;
    if (!garnet_msl_disk_cache_disabled(getenv("GARNET_NO_DISK_CACHE"))) {
        const char *baseDir = rdna4_msl_user_cache_dir();
        char dir[1024];
        if (baseDir && baseDir[0] &&
            garnet_msl_disk_dir(dir, sizeof(dir), baseDir, rdna4_msl_os_version())) {
            uint8_t *buf = NULL;
            size_t len = 0u;
            if (garnet_msl_disk_read_entry(dir, keyHex, &buf, &len, GARNET_MSL_DISK_MAX_BYTES) && buf && len) {
                dispatch_data_t dd = dispatch_data_create(buf, len, DISPATCH_TARGET_QUEUE_DEFAULT, DISPATCH_DATA_DESTRUCTOR_FREE);
                NSError *diskErr = nil;
                lib = [super newLibraryWithData:dd error:&diskErr];
                if (lib && error) *error = nil;
            }
        }
    }

    BOOL freshlyCompiled = NO;
    if (!lib) {
        lib = [super newLibraryWithSource:source options:options error:error];
        freshlyCompiled = (lib != nil);
    }
    if (lib) {
        garnet_msl_cache_complete(cache, keyHex, (uintptr_t)(__bridge void *)lib, 1);
        if (freshlyCompiled) rdna4_msl_try_disk_save(lib, keyHex);
        rdna4_speculative_prewarm_library(lib);
    } else {
        garnet_msl_cache_complete(cache, keyHex, 0, 0);
    }
    return lib;
}

- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options completionHandler:(MTLNewLibraryCompletionHandler)completionHandler {
    if (!completionHandler) return;
    NSString *srcCopy = [source copy];
    MTLCompileOptions *optCopy = [options copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            NSError *err = nil;
            id<MTLLibrary> lib = [self newLibraryWithSource:srcCopy options:optCopy error:&err];
            completionHandler(lib, err);
        }
    });
}

- (nullable id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
#if __has_include(<Metal/MTL4MachineLearningPipeline.h>) && __has_include(<Metal/MTL4MachineLearningCommandEncoder.h>)
    if (@available(macOS 26.0, *)) {
        BOOL handled = NO;
        id<MTLLibrary> mlLib = rdna4_mtl4_ml_load_library_url((id<MTLDevice>)self, url,
            ^id<MTLLibrary> _Nullable(NSError * _Nullable * _Nullable superErr) {
                return [super newLibraryWithURL:url error:superErr];
            }, &handled, error);
        if (handled) return mlLib;
    }
#endif
    return [super newLibraryWithURL:url error:error];
}

#ifdef GARNET_BUILTIN_FSR3
+ (void)initialize {
    if (self == GarnetDevice.class) garnet_metalfx_install();
}
#endif

- (id)compiler {
    id native = [super compiler];
    if (native) return native;
    static RDNA4ReflectionCompiler *compiler;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ compiler = [RDNA4ReflectionCompiler new]; });
    return compiler;
}
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor error:(NSError **)error {
    return (id<MTLBinaryArchive>)[[RDNA4BinaryArchive alloc] initWithDevice:self descriptor:descriptor error:error];
}
// Metal's archive, dynamic-library and MTL4-archive loaders all call +[MTLLoader sliceIDForDevice:...], which asserts
// (MTLReportFailure -> abort) when -targetDeviceArchitecture is nil; the _MTLDevice default is nil for a non-Apple
// device. Describe an architecture no shipped slice carries (Apple GPU slices are CPU_TYPE 0x1000013), so every
// loader that bypasses -newBinaryArchiveWithDescriptor:error: (e.g. +[_MTLBinaryArchive archiveTypeAtURL:...],
// MTLDynamicLibraryContainer, MTL4ArchiveImpl) finds no matching slice and reports an error instead of aborting.
- (id)targetDeviceArchitecture {
    static id arch;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class cls = objc_getClass("MTLTargetDeviceArchitecture");
        if (!cls) return;
        id a = [[cls alloc] init];
        if ([a respondsToSelector:@selector(setCpuType:)]) ((void (*)(id, SEL, uint32_t))objc_msgSend)(a, @selector(setCpuType:), RDNA4_TARGET_ARCH_CPUTYPE);
        if ([a respondsToSelector:@selector(setSubType:)]) ((void (*)(id, SEL, uint32_t))objc_msgSend)(a, @selector(setSubType:), RDNA4_TARGET_ARCH_SUBTYPE);
        if ([a respondsToSelector:@selector(setVersion:)]) ((void (*)(id, SEL, RDNA4TargetArchVersion))objc_msgSend)(a, @selector(setVersion:), (RDNA4TargetArchVersion){ 1, 0, 0 });
        if ([a respondsToSelector:@selector(setDriverVersion:)]) ((void (*)(id, SEL, uint64_t))objc_msgSend)(a, @selector(setDriverVersion:), 1);
        arch = a;
    });
    return arch;
}
// A non-nil architecture only makes slice lookup safe; it does not add native
// machine-code support. Do not inherit affirmative capability answers from Metal.
- (BOOL)supportsQueryTextureLOD {
    const rdna4x_backend_capabilities caps = rdna4_query_caps();
    return rdna4x_query_supported(&caps) ? YES : NO;
}
- (BOOL)supportsDynamicLibraries { return rdna4_dynlib_vft_translator_ready(); }
- (BOOL)supportsRenderDynamicLibraries { return rdna4_dynlib_vft_translator_ready(); }
- (BOOL)supportsBinaryArchives { return rdna4x_active(); }
- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)error {
    return (id<MTLDynamicLibrary>)[[RDNA4DynamicLibrary alloc] initWithDevice:self url:url error:error];
}
- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library error:(NSError **)error {
    return (id<MTLDynamicLibrary>)[[RDNA4DynamicLibrary alloc] initWithDevice:self library:library error:error];
}
- (id)newArchiveWithURL:(NSURL *)url error:(NSError **)error {
#if __has_include(<Metal/MTL4Archive.h>)
    if (@available(macOS 26.0, *)) {
        return rdna4_mtl4_archive_new(self, url, error);
    }
#endif
    if (error) *error = [NSError errorWithDomain:MTLBinaryArchiveDomain code:MTLBinaryArchiveErrorInvalidFile
        userInfo:@{ NSLocalizedDescriptionKey: @"Native Metal 4 archives are unavailable on this device." }];
    RDNA4_ONCE("native MTL4 archive declined");
    return nil;
}
- (id)newIndirectArgumentBufferLayoutWithStructType:(MTLStructType *)type {
    return [[RDNA4ArgumentLayout alloc] initWithType:type device:self depth:0];
}
- (id)newArgumentEncoderWithLayout:(id)layout {
    if (![layout isKindOfClass:RDNA4ArgumentLayout.class]) return nil;
    return [[RDNA4ArgumentEncoder alloc] initWithLayout:layout device:self];
}
- (id)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor *> *)arguments {
    RDNA4ArgumentLayout *layout = [[RDNA4ArgumentLayout alloc] initWithArguments:arguments device:self];
    return [self newArgumentEncoderWithLayout:layout];
}
- (id)newIndirectArgumentEncoderWithLayout:(id)layout { return [self newArgumentEncoderWithLayout:layout]; }
- (id)newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)binding API_AVAILABLE(macos(13.0)) {
    if (binding.type != MTLBindingTypeBuffer || !binding.bufferStructType) return nil;
    return [self newArgumentEncoderWithLayout:[self newIndirectArgumentBufferLayoutWithStructType:binding.bufferStructType]];
}

// S5.2a: scanout stats / release for `mtlprobe dispflip` (root test path; absent on every other Metal device).
- (NSDictionary *)rdna4ScanoutStats { return rdna4s_stats(); }
- (NSDictionary *)rdna4ScanoutRelease { return rdna4s_release_request(); }

// MTLAddDevice asserts [newDevice conformsToProtocol:@protocol(MTLDevice)] (Metal line 1054; seen on the PC
//. Apple's AppleParavirtDevice declares MTLDeviceSPI + MTLDevice + NSObject in its class
// protocol list (pvm.x86 baseProtocols); MTLIOAccelDevice declares none. Add the same conformance at load.
+ (void)load {
    const char *names[] = { "MTLDeviceSPI", "MTLDevice" };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        Protocol *p = objc_getProtocol(names[i]);
        BOOL added = p ? class_addProtocol(self, p) : NO;
        if (!p || (!added && !class_conformsToProtocol(self, p)))
            os_log_error(rdna4_oslog(), "GarnetMetal: +load protocol %{public}s found %d added %d", names[i], p != nil, added);
        else if (rdna4_verbose_log())
            os_log(rdna4_oslog(), "GarnetMetal: +load protocol %{public}s found %d added %d", names[i], p != nil, added);
    }
    const char *bnames[] = { "MTLBuffer", "MTLResource" };   // RDNA4Buffer conformance (no compile-time adoption)
    for (unsigned i = 0; i < sizeof(bnames) / sizeof(bnames[0]); i++) {
        Protocol *p = objc_getProtocol(bnames[i]);
        BOOL added = p ? class_addProtocol([RDNA4Buffer class], p) : NO;
        if (!p || (!added && !class_conformsToProtocol([RDNA4Buffer class], p)))
            os_log_error(rdna4_oslog(), "GarnetMetal: +load RDNA4Buffer protocol %{public}s found %d added %d", bnames[i], p != nil, added);
        else if (rdna4_verbose_log())
            os_log(rdna4_oslog(), "GarnetMetal: +load RDNA4Buffer protocol %{public}s found %d added %d", bnames[i], p != nil, added);
    }
    { const char *n[] = { "MTLTexture", "MTLResource" }; rdna4_add_protocols([RDNA4Texture class], n, 2, "RDNA4Texture"); }
    { const char *n[] = { "MTLRenderPipelineState" }; rdna4_add_protocols([RDNA4RenderPipelineState class], n, 1, "RDNA4RenderPipelineState"); }
    { const char *n[] = { "MTLCommandQueue" }; rdna4_add_protocols([RDNA4CommandQueue class], n, 1, "RDNA4CommandQueue"); }
    { const char *n[] = { "MTLCommandBuffer" }; rdna4_add_protocols([RDNA4CommandBuffer class], n, 1, "RDNA4CommandBuffer"); }
    { const char *n[] = { "MTLRenderCommandEncoder", "MTLCommandEncoder" }; rdna4_add_protocols([RDNA4RenderEncoder class], n, 2, "RDNA4RenderEncoder"); }
    { const char *n[] = { "MTLBlitCommandEncoder", "MTLCommandEncoder" }; rdna4_add_protocols([RDNA4BlitEncoder class], n, 2, "RDNA4BlitEncoder"); }
    { const char *n[] = { "MTLComputeCommandEncoder", "MTLCommandEncoder" }; rdna4_add_protocols([RDNA4ComputeEncoder class], n, 2, "RDNA4ComputeEncoder"); }
    { const char *n[] = { "MTLComputePipelineState" }; rdna4_add_protocols([RDNA4ComputePipelineState class], n, 1, "RDNA4ComputePipelineState"); }
    { const char *n[] = { "MTLSamplerState" }; rdna4_add_protocols([RDNA4SamplerState class], n, 1, "RDNA4SamplerState"); }
    { const char *n[] = { "MTLDepthStencilState" }; rdna4_add_protocols([RDNA4DepthStencilState class], n, 1, "RDNA4DepthStencilState"); }
    { const char *n[] = { "MTLFence" }; rdna4_add_protocols([RDNA4Fence class], n, 1, "RDNA4Fence"); }
    { const char *n[] = { "MTLHeap" }; rdna4_add_protocols([RDNA4Heap class], n, 1, "RDNA4Heap"); }
    { const char *n[] = { "MTLArgumentEncoder" }; rdna4_add_protocols([RDNA4ArgumentEncoder class], n, 1, "RDNA4ArgumentEncoder"); }
    { const char *n[] = { "MTLBinaryArchive" }; rdna4_add_protocols([RDNA4BinaryArchive class], n, 1, "RDNA4BinaryArchive"); }
    { const char *n[] = { "MTLDynamicLibrary" }; rdna4_add_protocols([RDNA4DynamicLibrary class], n, 1, "RDNA4DynamicLibrary"); }
    { const char *n[] = { "MTLFunctionHandle" }; rdna4_add_protocols([RDNA4FunctionHandle class], n, 1, "RDNA4FunctionHandle"); }
    { const char *n[] = { "MTLVisibleFunctionTable", "MTLResource" }; rdna4_add_protocols([RDNA4VisibleFunctionTable class], n, 2, "RDNA4VisibleFunctionTable"); }
    { const char *n[] = { "MTLCounter" }; rdna4_add_protocols([RDNA4Counter class], n, 1, "RDNA4Counter"); }
    { const char *n[] = { "MTLCounterSet" }; rdna4_add_protocols([RDNA4CounterSet class], n, 1, "RDNA4CounterSet"); }
    { const char *n[] = { "MTLCounterSampleBuffer" }; rdna4_add_protocols([RDNA4CounterSampleBuffer class], n, 1, "RDNA4CounterSampleBuffer"); }
    { const char *n[] = { "MTLHeap" }; rdna4_add_protocols([RDNA4SparseHeap class], n, 1, "RDNA4SparseHeap"); }
    { const char *n[] = { "MTLResourceStateCommandEncoder", "MTLCommandEncoder" }; rdna4_add_protocols([RDNA4ResourceStateEncoder class], n, 2, "RDNA4ResourceStateEncoder"); }
    { const char *n[] = { "MTLAccelerationStructure", "MTLResource" }; rdna4_add_protocols([GarnetAccelerationStructure class], n, 2, "GarnetAccelerationStructure"); }
    { const char *n[] = { "MTLAccelerationStructureCommandEncoder", "MTLCommandEncoder" }; rdna4_add_protocols([GarnetAccelerationStructureCommandEncoder class], n, 2, "GarnetAccelerationStructureCommandEncoder"); }
    { const char *n[] = { "MTLIntersectionFunctionTable", "MTLResource" }; rdna4_add_protocols([RDNA4IntersectionFunctionTable class], n, 2, "RDNA4IntersectionFunctionTable"); }
    { const char *n[] = { "MTLRenderPipelineState" }; rdna4_add_protocols([RDNA4MeshRenderPipelineState class], n, 1, "RDNA4MeshRenderPipelineState"); }
    if (objc_getProtocol("MTLLogState")) {
        const char *n[] = { "MTLLogState" };
        rdna4_add_protocols([RDNA4LogState class], n, 1, "RDNA4LogState");
    }
    {   // build 18: the census (garnet_census.h): which instance methods of the running system's Metal protocols do our classes lack? Computed here, logged by a process that gets a device (or printed with RDNA4M_CENSUS=1).
        const rdna4cen_pair pairs[] = { { [RDNA4RenderEncoder class], "RDNA4RenderEncoder", "MTLRenderCommandEncoder" }, { [RDNA4ComputeEncoder class], "RDNA4ComputeEncoder", "MTLComputeCommandEncoder" },
            { [RDNA4BlitEncoder class], "RDNA4BlitEncoder", "MTLBlitCommandEncoder" }, { [RDNA4CommandBuffer class], "RDNA4CommandBuffer", "MTLCommandBuffer" }, { self, "GarnetDevice", "MTLDevice" },
            { [RDNA4Texture class], "RDNA4Texture", "MTLTexture" }, { [RDNA4Buffer class], "RDNA4Buffer", "MTLBuffer" },
            { [RDNA4RenderPipelineState class], "RDNA4RenderPipelineState", "MTLRenderPipelineState" }, { [RDNA4ComputePipelineState class], "RDNA4ComputePipelineState", "MTLComputePipelineState" },   // (extra, beyond the contract: where RenderBox's newVisibleFunctionTableWithDescriptor:stage: lives)
            { [RDNA4CommandQueue class], "RDNA4CommandQueue", "MTLCommandQueue" }, { [RDNA4SamplerState class], "RDNA4SamplerState", "MTLSamplerState" }, { [RDNA4DepthStencilState class], "RDNA4DepthStencilState", "MTLDepthStencilState" },
            { [RDNA4Fence class], "RDNA4Fence", "MTLFence" }, { [RDNA4Heap class], "RDNA4Heap", "MTLHeap" }, { Nil, NULL, NULL } };
        unsigned total = rdna4cen_run(pairs);
        if (garnet_getenv("GARNET_CENSUS", "RDNA4M_CENSUS")) { for (NSString *l in rdna4cen_lines) fprintf(stderr, "%s\n", l.UTF8String); fprintf(stderr, "census: %u selector(s) missing in all\n", total); }
    }
}
// build 18: the census lines saved by +load, logged once by a process that got a device.
static void rdna4_census_log(void) {
    if (!rdna4_verbose_log() && !garnet_getenv("GARNET_CENSUS", "RDNA4M_CENSUS")) return;
    static _Atomic int done_; if (atomic_exchange(&done_, 1)) return;
    for (NSString *l in rdna4cen_lines) RDNA4LOG("%s", l.UTF8String);
    RDNA4LOG("census: %lu (class, selector) pair(s) missing in this process", (unsigned long)rdna4cen_missing_set.count);
}

// lazyInitialize: log, then run the base (only if some superclass implements it).
- (void)lazyInitialize {
    Class sup = class_getSuperclass([GarnetDevice class]);
    BOOL has = class_getInstanceMethod(sup, @selector(lazyInitialize)) != NULL;
    RDNA4LOG("lazyInitialize (super implements: %d)", has);
    if (has) [super lazyInitialize];
}

// ---- 10a: buffers ----
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    RDNA4LOGR("newBufferWithLength:%lu options:0x%lx", (unsigned long)length, (unsigned long)options);
    if (length == 0) { RDNA4LOG_WARN("newBuffer: refused length"); return nil; }
    if (((options >> 4) & 0xF) > 2) {   // 11e: Shared, Managed, Private
        RDNA4LOG_WARN("newBuffer: storage mode %lu not supported (Memoryless)", (unsigned long)((options >> 4) & 0xF));
        return nil;
    }
    NSError *err = nil;
    RDNA4Buffer *b = [[RDNA4Buffer alloc] initWithDevice:self length:length options:options error:&err];
    if (!b) RDNA4LOG_ERR("newBuffer: failed: %s", err.localizedDescription.UTF8String);
    return b;
}

- (id)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options {
    RDNA4LOGR("newBufferWithBytes:length:%lu options:0x%lx", (unsigned long)length, (unsigned long)options);
    const MTLResourceOptions allocOptions = (bytes && ((options >> 4) & 0xF) == 1u)
        ? (options | RDNA4_OPT_INIT_BYTES) : options;
    RDNA4Buffer *b = [self newBufferWithLength:length options:allocOptions];
    if (b && [b contents] && bytes) {
        memcpy([b contents], bytes, length);
        if ([b rdna4ManagedDual]) [b didModifyRange:NSMakeRange(0, length)];
    }
    else if (b && bytes) RDNA4LOG_WARN("newBufferWithBytes: buffer has no CPU mapping (Private): contents NOT copied");
    return b;
}

// ---- 11e: samplers ----
- (id)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)d {
    RDNA4LOGR("newSamplerStateWithDescriptor:");
    NSError *err = nil;
    RDNA4SamplerState *s = [[RDNA4SamplerState alloc] initWithDevice:self descriptor:d error:&err];
    if (!s) RDNA4LOG_ERR("newSamplerState: failed: %s", err.localizedDescription.UTF8String);
    return s;
}

static BOOL rdna4_compute_desc_cacheable(MTLComputePipelineDescriptor *desc) {
    if (!desc) return YES;
    if ([desc respondsToSelector:@selector(supportIndirectCommandBuffers)] && desc.supportIndirectCommandBuffers) return NO;
    if ([desc respondsToSelector:@selector(binaryArchives)] && desc.binaryArchives.count > 0u) return NO;
    if ([desc respondsToSelector:@selector(linkedFunctions)] && desc.linkedFunctions) {
        MTLLinkedFunctions *lf = desc.linkedFunctions;
        if (lf.functions.count || lf.binaryFunctions.count || lf.privateFunctions.count || lf.groups.count) return NO;
    }
    if ([desc respondsToSelector:@selector(preloadedLibraries)] && desc.preloadedLibraries.count > 0u) return NO;
    if ([desc respondsToSelector:@selector(supportAddingBinaryFunctions)] && desc.supportAddingBinaryFunctions) return NO;
    return YES;
}

// Compute misses use bounded waits then temporary placeholders for WS/admitted
// apps. The existing hot-swap registration replaces them when translation arrives.
- (id)rdna4NewComputePipeline:(id)fn descriptor:(MTLComputePipelineDescriptor *)desc options:(NSUInteger)opts error:(NSError **)error {
    if (error) *error = nil;
    NSString *cacheLabel = desc ? desc.label : nil;
    const BOOL cacheEligible = (!opts && fn && !rdna4_force_fallback() && rdna4_lk_for(fn) == nil &&
                                rdna4_compute_desc_cacheable(desc)) ? YES : NO;
    if (cacheEligible) {
        RDNA4ComputePipelineState *cached = rdna4_compute_pso_cache_get_labeled(self, fn, cacheLabel);
        if (cached) return cached;
    }
    NSError *e = nil;
    NSError *inprocFailure = nil;
    RDNA4_LK_SCOPE;   // descriptor variants install the kernel's link context inside this scope
    if (desc) rdna4x_linkage_compute(desc);
    else if (rdna4_lk_for(fn) == nil) rdna4_lk_install(2, nil);
    RDNA4ComputePipelineState *p = desc
        ? [[RDNA4ComputePipelineState alloc] initWithDevice:self descriptor:desc options:opts error:&e]
        : [[RDNA4ComputePipelineState alloc] initWithDevice:self function:fn error:&e];
    if (p) {
        if (cacheEligible) rdna4_compute_pso_cache_put_labeled(self, fn, cacheLabel, p);
        return p;
    }
    if ((opts & RDNA4_PIPELINE_OPT_FAIL_ON_ARCHIVE_MISS) || [e.domain isEqualToString:MTLBinaryArchiveDomain]) {
        RDNA4LOG_WARN("compute pipeline binary archive failure: %s", e.localizedDescription.UTF8String);
        if (error) *error = e;
        return nil;
    }
    const BOOL inproc = (e.code == 41 && rdna4x_active()) ? YES : NO;
    if (inproc) RDNA4LOG("compute pipeline: not in the bundle's spvcache (%s); trying the in-process translation", e.localizedDescription.UTF8String);
    else RDNA4LOG_ERR("compute pipeline creation failed: %s", e.localizedDescription.UTF8String);
    const BOOL backendReady = !inproc || rdna4_radv_open(&inprocFailure);
    const uint64_t computeDeadline = rdna4_is_ws()
        ? (rdna4_now() + (uint64_t)RDNA4G_SYNC_WAIT_WS_MS * 1000000ull)
        : UINT64_MAX;
    NSData *directSpv = nil, *directMeta = nil;
    if (inproc && backendReady &&
        rdna4x_translate_fn_with_samples_out(fn, "kernel", computeDeadline, 0u, &directSpv, &directMeta, &inprocFailure)) {
        NSError *e3 = nil;
        RDNA4ComputePipelineState *p3 = nil;
        if (directSpv.length && directMeta.length && (!desc || rdna4_compute_desc_cacheable(desc))) {
            NSString *fname = (fn && [fn respondsToSelector:@selector(name)]) ? [fn name] : @"?";
            p3 = [[RDNA4ComputePipelineState alloc] initWithDevice:self function:fn spv:directSpv metaData:directMeta meta:nil fname:fname error:&e3];
            if (p3 && desc.label) [p3 setLabel:desc.label];
        } else {
            p3 = desc
                ? [[RDNA4ComputePipelineState alloc] initWithDevice:self descriptor:desc options:opts error:&e3]
                : [[RDNA4ComputePipelineState alloc] initWithDevice:self function:fn error:&e3];
        }
        if (p3) {
            if (cacheEligible) rdna4_compute_pso_cache_put_labeled(self, fn, cacheLabel, p3);
            return p3;
        }
        inprocFailure = e3 ?: rdna4_err(100, @"pipeline initializer returned nil without an NSError after in-process translation");
        RDNA4LOG_ERR("compute pipeline creation failed after the in-process translation: %s", inprocFailure.localizedDescription.UTF8String);
    }
    if (!inproc && e.code == 41 && rdna4g_syncwait_applies(rdna4_is_ws(), atomic_load(&rdna4_app_admitted), rdna4_force_fallback(), rdna4_test_fb_as_ws())) {
        // Dump before waiting: WS gets 250 ms, admitted apps 3 s, subject to the process strikes budget.
        NSMutableArray *dp = [NSMutableArray array], *dn = [NSMutableArray array];
        rdna4_dump_function(fn, "kernel", dp, dn);
        NSString *ksha = rdna4_fn_sha(fn);
        if (ksha && rdna4_sync_wait("kernel", @[ ksha ], YES)) {
            NSError *e2 = nil;
            RDNA4ComputePipelineState *p2 = desc
                ? [[RDNA4ComputePipelineState alloc] initWithDevice:self descriptor:desc options:opts error:&e2]
                : [[RDNA4ComputePipelineState alloc] initWithDevice:self function:fn error:&e2];
            if (p2) {
                if (cacheEligible) rdna4_compute_pso_cache_put(self, fn, p2);
                return p2;
            }
            RDNA4LOG_ERR("compute pipeline creation failed after the wait: %s", e2.localizedDescription.UTF8String);
        }
    }
    RDNA4LinkCtx *lk = rdna4_lk_for(fn);
    const BOOL noStage2Fallback = (lk && lk->requireStage2) ? YES : NO;
    if (e.code == 41 && !noStage2Fallback && rdna4_fallback_ok()) {
        // WS/admitted apps need a valid pipeline to avoid MPS/Metal aborts.
        // Its dispatches are temporary no-ops until hot-swap installs the real shader.
        NSMutableArray *paths = [NSMutableArray array], *notes = [NSMutableArray array];
        if (!inproc) rdna4_dump_function(fn, "kernel", paths, notes);
        RDNA4LOG_WARN("COMPUTE FALLBACK %s (%s); %s: %s", ([fn respondsToSelector:@selector(name)] ? [fn name] : @"?").UTF8String, e.localizedDescription.UTF8String, inproc ? "not dumped (in-process translation did not produce it)" : "AIR dumped", [paths componentsJoinedByString:@"; "].UTF8String);
        return [[RDNA4ComputePipelineState alloc] initPlaceholderWithDevice:self function:fn];
    }
    if (e.code == 41) {
        if (inproc) {
            NSString *failure = inprocFailure.localizedDescription ?: @"no in-process failure reason was reported";
            NSString *message = [failure hasPrefix:@"in-process translation failed for"]
                ? [NSString stringWithFormat:@"GarnetMetal: compute pipeline: %@", failure]
                : [NSString stringWithFormat:@"GarnetMetal: compute pipeline: pipeline creation after in-process translation failed: %@", failure];
            e = [NSError errorWithDomain:@"GarnetMetal" code:100 userInfo:@{
                NSLocalizedDescriptionKey:message,
                NSUnderlyingErrorKey:inprocFailure ?: rdna4_err(100, message)
            }];
        } else {
            NSMutableArray *paths = [NSMutableArray array], *notes = [NSMutableArray array];
            rdna4_dump_function(fn, "kernel", paths, notes);
            NSString *status = paths.count ? @"AIR dumped for offline translation" : @"AIR dump did not produce a file";
            e = rdna4_err(100, [NSString stringWithFormat:@"GarnetMetal: compute pipeline not in spvcache; %@: %@%@",
                status, [paths componentsJoinedByString:@"; "],
                notes.count ? [@" | problems: " stringByAppendingString:[notes componentsJoinedByString:@"; "]] : @""]);
        }
        RDNA4LOG_ERR("%s", e.localizedDescription.UTF8String);
    }
    if (error) *error = e;
    return nil;
}
- (id)rdna4NewComputePipeline:(id)fn error:(NSError **)error {
    return [self rdna4NewComputePipeline:fn descriptor:nil options:0 error:error];
}
- (id)newComputePipelineStateWithFunction:(id)fn error:(NSError **)error { RDNA4LOG("newComputePipelineStateWithFunction:error:"); return [self rdna4NewComputePipeline:fn error:error]; }
- (id)rdna4NewComputePipeline:(id)fn descriptor:(MTLComputePipelineDescriptor *)desc stageInputDescriptor:(MTLStageInputOutputDescriptor *)descriptor options:(NSUInteger)o reflection:(MTLComputePipelineReflection **)r error:(NSError **)error {
    if (error) *error = nil;
    if (r) *r = nil;
    RDNA4ComputePipelineState *pipeline = [self rdna4NewComputePipeline:fn descriptor:desc options:o error:error];
    if (!pipeline || !(o & 3u)) return pipeline;   // BindingInfo | BufferTypeInfo
    NSData *data = rdna4_function_reflection_data(fn);
    Class factory = NSClassFromString(@"MTLComputePipelineReflectionInternal");
    MTLComputePipelineReflection *reflection = nil;
    if (data && [factory instancesRespondToSelector:@selector(initWithSerializedData:serializedStageInputDescriptor:device:options:flags:)])
        reflection = [[factory alloc] initWithSerializedData:data serializedStageInputDescriptor:[descriptor newSerializedDescriptor]
            device:self options:o flags:(RDNA4ReflectionFlags){0}];
    else if (rdna4_fn_is_glir(fn))
        reflection = rdna4_glir_compute_reflection(fn, error);
    if (!reflection) {
        if (error && !*error) *error = rdna4_err(101, @"Compute function reflection is unavailable");
        return nil;
    }
    if (!rdna4_argument_reflection(fn, rdna4nc_stage_arguments(reflection, RDNA4NC_COMPUTE))) {
        if (error) *error = rdna4_err(101, @"Compute argument pointer reflection does not match its encoded layout");
        return nil;
    }
    [pipeline rdna4SetReflection:reflection];
    if (r) *r = reflection;
    return pipeline;
}
- (id)rdna4NewComputePipeline:(id)fn stageInputDescriptor:(MTLStageInputOutputDescriptor *)descriptor options:(NSUInteger)o reflection:(MTLComputePipelineReflection **)r error:(NSError **)error {
    return [self rdna4NewComputePipeline:fn descriptor:nil stageInputDescriptor:descriptor options:o reflection:r error:error];
}
- (id)newComputePipelineStateWithFunction:(id)fn options:(NSUInteger)o reflection:(MTLComputePipelineReflection **)r error:(NSError **)error {
    RDNA4LOG("newComputePipelineStateWithFunction:options:reflection:error:"); return [self rdna4NewComputePipeline:fn stageInputDescriptor:nil options:o reflection:r error:error]; }
- (void)newComputePipelineStateWithFunction:(id)fn completionHandler:(void (^)(id, NSError *))h {
    if (!h) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ @autoreleasepool {
        NSError *e = nil; id p = [self rdna4NewComputePipeline:fn error:&e]; h(p, e);
    }}); }
- (void)newComputePipelineStateWithFunction:(id)fn options:(NSUInteger)o completionHandler:(void (^)(id, id, NSError *))h {
    if (!h) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ @autoreleasepool {
        NSError *e = nil; MTLComputePipelineReflection *r = nil;
        id p = [self rdna4NewComputePipeline:fn stageInputDescriptor:nil options:o reflection:&r error:&e]; h(p, r, e);
    }}); }
// native #12 luma: QuartzCore's CA::OGL::MetalContext::get_compute_pipeline (compute_average_luma, glass backdrop tint, Reduce Transparency off) sends
// -newComputePipelineStateWithDescriptor:error: (CONFIRMED: selector reference at QuartzCore 0x7ff80d2e6c74 resolves through the cache). That selector was not
// implemented here, the inherited one returned nil although the spvcache has the kernel, and QuartzCore aborts on nil (abort_with_payload, function=compute_average_luma).
static BOOL rdna4_compute_desc_wants_icb(MTLComputePipelineDescriptor *d, NSError **error) {
#ifndef RDNA4_COMPUTE_ICB_ENABLED
    if (d && [d respondsToSelector:@selector(supportIndirectCommandBuffers)] && d.supportIndirectCommandBuffers) {
        if (error) *error = rdna4_err(61, @"compute indirect command buffers are outside the Metal 2 baseline");
        return YES;
    }
#else
    (void)d; (void)error;
#endif
    return NO;
}
- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)error {
    if (rdna4_compute_desc_wants_icb(d, error)) return nil;
    RDNA4LOG("newComputePipelineStateWithDescriptor:error:");
    return [self rdna4NewComputePipeline:d.computeFunction descriptor:d options:0 error:error];
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d completionHandler:(void (^)(id, NSError *))h {
    if (!h) return;
    MTLComputePipelineDescriptor *saved = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ @autoreleasepool {
        NSError *e = nil;
        if (rdna4_compute_desc_wants_icb(saved, &e)) { h(nil, e); return; }
        id p = [self rdna4NewComputePipeline:saved.computeFunction descriptor:saved options:0 error:&e]; h(p, e);
    }}); }
- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(NSUInteger)o reflection:(MTLComputePipelineReflection **)r error:(NSError **)error {
    if (rdna4_compute_desc_wants_icb(d, error)) return nil;
    RDNA4LOG("newComputePipelineStateWithDescriptor:options:reflection:error:");
    return [self rdna4NewComputePipeline:d.computeFunction descriptor:d stageInputDescriptor:d.stageInputDescriptor options:o reflection:r error:error];
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(NSUInteger)o completionHandler:(void (^)(id, id, NSError *))h {
    if (!h) return;
    MTLComputePipelineDescriptor *saved = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ @autoreleasepool {
        NSError *e = nil; MTLComputePipelineReflection *r = nil;
        if (rdna4_compute_desc_wants_icb(saved, &e)) { h(nil, nil, e); return; }
        id p = [self rdna4NewComputePipeline:saved.computeFunction descriptor:saved stageInputDescriptor:saved.stageInputDescriptor options:o reflection:&r error:&e]; h(p, r, e);
    }}); }

// ---- 10c: textures ----
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d {
    RDNA4LOGR("newTextureWithDescriptor: %lux%lu pf %lu usage 0x%lx", (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.pixelFormat, (unsigned long)d.usage);
    NSError *err = nil;
    RDNA4Texture *t = [[RDNA4Texture alloc] initWithDevice:self descriptor:d error:&err];
    if (!t) RDNA4LOG_WARN("newTextureWithDescriptor NIL: pf %lu type %lu usage 0x%lx storage %lu %lux%lux%lu mips %lu array %lu samples %lu (%s)", (unsigned long)d.pixelFormat, (unsigned long)d.textureType,
                          (unsigned long)d.usage, (unsigned long)d.storageMode, (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.depth, (unsigned long)d.mipmapLevelCount,
                          (unsigned long)d.arrayLength, (unsigned long)d.sampleCount, err.localizedDescription.UTF8String);
    return t;
}

// 11h.6: IOSurface-backed texture (plane 0 of a single-plane 32 bpp surface); nil + log when the surface cannot be imported.
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)s plane:(NSUInteger)plane {
    RDNA4LOGR("newTextureWithDescriptor:iosurface:plane: %lux%lu pf %lu usage 0x%lx plane %lu", (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.pixelFormat, (unsigned long)d.usage, (unsigned long)plane);
    NSError *err = nil;
    RDNA4Texture *t = [[RDNA4Texture alloc] initWithDevice:self descriptor:d iosurface:s plane:plane error:&err];
    if (!t) RDNA4LOG_WARN("newTextureWithDescriptor:iosurface:plane: NIL: pf %lu type %lu usage 0x%lx storage %lu %lux%lu plane %lu (%s)", (unsigned long)d.pixelFormat, (unsigned long)d.textureType,
                          (unsigned long)d.usage, (unsigned long)d.storageMode, (unsigned long)d.width, (unsigned long)d.height, (unsigned long)plane, err.localizedDescription.UTF8String);
    return t;
}

// ---- 12: client-memory buffers and textures (QuartzCore: -newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:, 4 per second at the login screen) ----
- (id)newBufferWithBytesNoCopy:(void *)p length:(NSUInteger)len options:(MTLResourceOptions)o deallocator:(void (^)(void *, NSUInteger))d {
    RDNA4LOGR("newBufferWithBytesNoCopy:length:%lu options:0x%lx", (unsigned long)len, (unsigned long)o);
    NSError *e = nil; RDNA4Buffer *b = [[RDNA4Buffer alloc] initWithDevice:self bytesNoCopy:p length:len options:o deallocator:d error:&e];
    if (!b) RDNA4LOG_WARN("newBufferWithBytesNoCopy: NIL: %s", e.localizedDescription.UTF8String);   // a refused buffer never owned the memory: the deallocator is NOT called
    return b;
}
- (id)rdna4NoCopyTexture:(void *)p length:(NSUInteger)len deallocator:(void (^)(void *, NSUInteger))dl descriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr what:(const char *)what {
    RDNA4Buffer *b = [self newBufferWithBytesNoCopy:p length:len options:MTLResourceStorageModeShared deallocator:dl];
    if (!b) { RDNA4LOG_WARN("%s: NIL (buffer over the client memory refused); pf %lu type %lu usage 0x%lx storage %lu %lux%lu", what, (unsigned long)d.pixelFormat, (unsigned long)d.textureType,
                            (unsigned long)d.usage, (unsigned long)d.storageMode, (unsigned long)d.width, (unsigned long)d.height); return nil; }
    return [b newTextureWithDescriptor:d offset:off bytesPerRow:bpr];   // the texture keeps the buffer, the buffer keeps the memory until the deallocator runs
}
- (id)newTiledTextureWithBytesNoCopy:(void *)p length:(NSUInteger)len descriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr {
    return [self rdna4NoCopyTexture:p length:len deallocator:nil descriptor:d offset:off bytesPerRow:bpr what:"newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:"];
}
- (id)newTiledTextureWithBytesNoCopy:(void *)p length:(NSUInteger)len deallocator:(void (^)(void *, NSUInteger))dl descriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr {
    return [self rdna4NoCopyTexture:p length:len deallocator:dl descriptor:d offset:off bytesPerRow:bpr what:"newTiledTextureWithBytesNoCopy:length:deallocator:descriptor:offset:bytesPerRow:"];
}
- (id)newTextureWithBytesNoCopy:(void *)p length:(NSUInteger)len descriptor:(MTLTextureDescriptor *)d deallocator:(void (^)(void *, NSUInteger))dl {
    const RDNA4Fmt *f = rdna4_fmt(d.pixelFormat);
    return [self rdna4NoCopyTexture:p length:len deallocator:dl descriptor:d offset:0 bytesPerRow:f ? d.width * f->bpp : 0 what:"newTextureWithBytesNoCopy:length:descriptor:deallocator:"];
}

// The heap query is the same cold/hot path: open RADV once, create an unbound
// temporary resource with the constructor's createInfo, ask requirements2, and
// destroy it without allocating memory. SizeAndAlign includes the heap's
// placement extent, not just the bytes charged to -usedSize.
static BOOL rdna4_heap_query_extent(VkMemoryRequirements mr, BOOL hostImport,
                                    NSUInteger *size, NSUInteger *align) {
    if (!size || !align) return NO;
    uint64_t extent = 0, a = 0;
    if (!rdna4ha_query_extent(mr.size, mr.alignment, RDNA4R.lim.bufferImageGranularity,
                              hostImport ? 1 : 0, RDNA4R.hostAlign, &extent, &a) ||
        extent > NSUIntegerMax || a > NSUIntegerMax)
        return NO;
    *size = (NSUInteger)extent;
    *align = (NSUInteger)a;
    return YES;
}

static BOOL rdna4_heap_buffer_size_align(NSUInteger len, NSUInteger opts,
                                         NSUInteger *size, NSUInteger *align) {
    if (size) *size = 0;
    if (align) *align = 0;
    if (!len || !size || !align) return NO;
    NSError *error = nil;
    if (!rdna4_radv_open(&error)) {
        RDNA4LOG_ERR("heapBufferSizeAndAlignWithLength: RADV open failed: %s; size 0",
                     error.localizedDescription.UTF8String);
        return NO;
    }
    unsigned sm = (unsigned)((opts >> 4) & 0xF);
    if (sm > 2) {
        RDNA4LOG_WARN("heapBufferSizeAndAlignWithLength: storage mode Memoryless is not supported; size 0");
        return NO;
    }
    rdna4dc_caps caps = rdna4_device_caps();
    if (!rdna4dc_buffer_ok(&caps, len)) {
        RDNA4LOG_WARN("heapBufferSizeAndAlignWithLength: length %lu exceeds the Vulkan buffer limit; size 0",
                      (unsigned long)len);
        return NO;
    }
    BOOL hostImport = sm < 2 && len > (64ull << 20);
    if (hostImport && (!RDNA4R.hostExt || !rdna4_vkGetMHPP)) {
        RDNA4LOG_WARN("heapBufferSizeAndAlignWithLength: large Shared/Managed buffers require coherent host import; size 0");
        return NO;
    }
    if (!RDNA4P.bmr2) {
        RDNA4LOG_WARN("heapBufferSizeAndAlignWithLength: vkGetBufferMemoryRequirements2 is unavailable; size 0");
        return NO;
    }
    static _Atomic uint64_t cachedBufAlign;
    if (!hostImport) {
        const uint64_t alignCache = atomic_load_explicit(&cachedBufAlign, memory_order_acquire);
        if (__builtin_expect(alignCache != 0ull, 1)) {
            uint64_t extent = 0, a = 0;
            if (rdna4ha_buffer_query_fast((uint64_t)len, alignCache, RDNA4R.lim.bufferImageGranularity, &extent, &a) &&
                extent <= NSUIntegerMax && a <= NSUIntegerMax) {
                *size = (NSUInteger)extent;
                *align = (NSUInteger)a;
                return YES;
            }
            return NO;
        }
    }
    VkExternalMemoryBufferCreateInfo external = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    VkBufferCreateInfo create = rdna4_heap_buffer_create_info(len, hostImport ? &external : NULL);
    VkBuffer buffer = VK_NULL_HANDLE;
    VkResult result = vkCreateBuffer(RDNA4R.dev, &create, NULL, &buffer);
    if (result != VK_SUCCESS || !buffer) {
        RDNA4LOG_ERR("heapBufferSizeAndAlignWithLength: vkCreateBuffer = %d handle %p; size 0",
                     result, (void *)buffer);
        return NO;
    }
    VkMemoryRequirements mr;
    BOOL queried = rdna4_requirements2(buffer, VK_NULL_HANDLE, &mr, NULL, NULL, YES);
    vkDestroyBuffer(RDNA4R.dev, buffer, NULL);
    if (!queried) {
        RDNA4LOG_ERR("heapBufferSizeAndAlignWithLength: buffer requirements2 query failed; size 0");
        return NO;
    }
    if (!hostImport && mr.alignment && !(mr.alignment & (mr.alignment - 1)) &&
        mr.size == rdna4ha_alup((uint64_t)len, (uint64_t)mr.alignment)) {
        atomic_store_explicit(&cachedBufAlign, (uint64_t)mr.alignment, memory_order_release);
    }
    if (!rdna4_heap_query_extent(mr, hostImport, size, align)) {
        RDNA4LOG_ERR("heapBufferSizeAndAlignWithLength: invalid buffer requirement (size %llu alignment %llu); size 0",
                     (unsigned long long)mr.size, (unsigned long long)mr.alignment);
        *size = *align = 0;
        return NO;
    }
    return YES;
}

static BOOL rdna4_heap_image_size_align(MTLTextureDescriptor *d,
                                        NSUInteger *size, NSUInteger *align) {
    if (size) *size = 0;
    if (align) *align = 0;
    if (!d || !size || !align) return NO;
    NSError *error = nil;
    if (!rdna4_radv_open(&error)) {
        RDNA4LOG_ERR("heapTextureSizeAndAlignWithDescriptor: RADV open failed: %s; size 0",
                     error.localizedDescription.UTF8String);
        return NO;
    }
    if (!RDNA4P.imr2) {
        RDNA4LOG_WARN("heapTextureSizeAndAlignWithDescriptor: vkGetImageMemoryRequirements2 is unavailable; size 0");
        return NO;
    }
    rdna4_heap_image_plan plan;
    if (!rdna4_heap_image_plan_make(d, YES, &plan, &error)) {
        RDNA4LOG_WARN("heapTextureSizeAndAlignWithDescriptor: %s; size 0",
                      error.localizedDescription.UTF8String);
        return NO;
    }
    VkImage image = VK_NULL_HANDLE;
    VkResult result = vkCreateImage(RDNA4R.dev, &plan.create, NULL, &image);
    if (result != VK_SUCCESS || !image) {
        RDNA4LOG_ERR("heapTextureSizeAndAlignWithDescriptor: vkCreateImage = %d handle %p; size 0",
                     result, (void *)image);
        return NO;
    }
    VkMemoryRequirements mr;
    BOOL queried = rdna4_requirements2(VK_NULL_HANDLE, image, &mr, NULL, NULL, YES);
    vkDestroyImage(RDNA4R.dev, image, NULL);
    if (!queried) {
        RDNA4LOG_ERR("heapTextureSizeAndAlignWithDescriptor: image requirements2 query failed; size 0");
        return NO;
    }
    if (!rdna4_heap_query_extent(mr, NO, size, align)) {
        RDNA4LOG_ERR("heapTextureSizeAndAlignWithDescriptor: invalid image requirement (size %llu alignment %llu); size 0",
                     (unsigned long long)mr.size, (unsigned long long)mr.alignment);
        *size = *align = 0;
        return NO;
    }
    return YES;
}

// ---- m11 H1: heaps (see RDNA4Heap / RDNA4SparseHeap) ----
- (id)newHeapWithDescriptor:(MTLHeapDescriptor *)d {
    RDNA4LOG("newHeapWithDescriptor: size %lu storage %lu cache %lu hazard %lu type %lu", (unsigned long)d.size, (unsigned long)d.storageMode, (unsigned long)d.cpuCacheMode, (unsigned long)d.hazardTrackingMode, (unsigned long)d.type);
    if (d && (NSInteger)d.type == RDNA4SP_HEAP_SPARSE) return rdna4_sparse_heap_new(self, d, NULL);
    return [[RDNA4Heap alloc] initWithDevice:self descriptor:d];
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)len options:(MTLResourceOptions)o {
    NSUInteger size = 0, align = 0;
    (void)rdna4_heap_buffer_size_align(len, o, &size, &align);
    return (MTLSizeAndAlign){ size, align };
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d {
    NSUInteger size = 0, align = 0;
    (void)rdna4_heap_image_size_align(d, &size, &align);
    return (MTLSizeAndAlign){ size, align };
}

// ---- gap census: depth/stencil state, fences, limits ----
- (id)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)d {
    RDNA4LOG("newDepthStencilStateWithDescriptor:");
    return [[RDNA4DepthStencilState alloc] initWithDevice:self descriptor:d];
}
// MTLIOAccelDevice -newFence SEGVs on this device (measured: -[MTLIOAccelDevice newFence] -> _dispatch_sync_f on a NULL queue).
- (id)newFence { RDNA4LOG("newFence"); return [[RDNA4Fence alloc] initWithDevice:self]; }
// MTLIOAccelDevice -currentAllocatedSize SEGVs on this device (measured: it reads the IOAccel resource pool we do not have).
- (NSUInteger)currentAllocatedSize { return (NSUInteger)atomic_load(&rdna4_alloc_total); }
- (NSUInteger)maxThreadgroupMemoryLength { return rdna4_device_caps().shared_memory; }
// The decoder combines this backend offset limit with each type's alignment (resource structs can be 8).
- (NSUInteger)minConstantBufferAlignmentBytes {
    NSUInteger alignment = 4;
    if (RDNA4R.ok) {
        alignment = MAX(alignment, (NSUInteger)RDNA4R.lim.minUniformBufferOffsetAlignment);
        alignment = MAX(alignment, (NSUInteger)RDNA4R.lim.minStorageBufferOffsetAlignment);
    }
    return alignment;
}
- (MTLSize)maxThreadsPerThreadgroup {
    rdna4dc_caps caps = rdna4_device_caps();
    return MTLSizeMake(caps.workgroup_size[0], caps.workgroup_size[1], caps.workgroup_size[2]);
}
// bundle 10: 1 always; 2 / 4 / 8 when the device's framebuffer colour AND depth/stencil counts include them (RADV open); before RADV is open (asking must not open it) 4 only, which Vulkan requires of every device.
- (BOOL)supportsSampleCount:(NSUInteger)n { unsigned m = rdna4_ms_mask(); return rdna4ms_device_supports((unsigned long)n, RDNA4R.ok ? 1 : 0, m, m) ? YES : NO; }
- (BOOL)supportsTextureSampleCount:(NSUInteger)n { return [self supportsSampleCount:n]; }
- (NSUInteger)iosurfaceTextureAlignmentBytes { return 32; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)pf { (void)pf; return 256; }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)pf { (void)pf; return 256; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)supportsUnalignedVertexFetch { return YES; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier2; }
- (BOOL)areProgrammableSamplePositionsSupported { return RDNA4R.ok ? RDNA4R.sampleLocationsExt : YES; }
- (BOOL)areRasterOrderGroupsSupported { return RDNA4R.ok ? RDNA4R.fragInterlock : YES; }
- (BOOL)supportsBCTextureCompression { return RDNA4R.ok ? RDNA4R.bcCompression : YES; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return YES; }
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count == 1; }
- (BOOL)supportsRaytracing { return rdna4_rt_runtime_supports_raytracing(); }
- (BOOL)supportsRaytracingFromRender { return rdna4_rt_runtime_supports_raytracing_from_render(); }
- (BOOL)supportsPrimitiveMotionBlur { return rdna4_rt_runtime_supports_primitive_motion_blur(); }
- (BOOL)supportsFunctionPointers { return rdna4_dynlib_vft_translator_ready(); }
- (BOOL)supportsFunctionPointersFromRender { return rdna4_dynlib_vft_translator_ready(); }
- (BOOL)supportsPullModelInterpolation {
    const rdna4dc_metal3_caps m3 = rdna4_metal3_caps();
    return rdna4dc_metal3_pull_model_ok(&m3) ? YES : NO;
}
- (BOOL)supportsShaderBarycentricCoordinates {
    const rdna4dc_metal3_caps m3 = rdna4_metal3_caps();
    return rdna4dc_metal3_barycentric_ok(&m3) ? YES : NO;
}
- (NSArray<id<MTLCounterSet>> *)counterSets { return rdna4_device_counter_sets(); }
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint {
    return rdna4_device_supports_counter_sampling(samplingPoint);
}
- (id<MTLCounterSampleBuffer>)newCounterSampleBufferWithDescriptor:(MTLCounterSampleBufferDescriptor *)descriptor
                                                             error:(NSError **)error {
    return rdna4_device_new_counter_sample_buffer(self, descriptor, error);
}
#if __has_include(<Metal/MTLLogState.h>)
- (nullable id<MTLLogState>)newLogStateWithDescriptor:(MTLLogStateDescriptor *)descriptor
                                                error:(NSError **)error API_AVAILABLE(macos(15.0)) {
    RDNA4LOG("newLogStateWithDescriptor:error:");
    return rdna4_device_new_log_state(self, descriptor, error);
}
#else
- (id)newLogStateWithDescriptor:(id)descriptor error:(NSError **)error {
    RDNA4LOG("newLogStateWithDescriptor:error:");
    return rdna4_device_new_log_state(self, descriptor, error);
}
#endif
- (void)sampleTimestamps:(MTLTimestamp *)cpuTimestamp gpuTimestamp:(MTLTimestamp *)gpuTimestamp {
    rdna4_device_sample_timestamps(cpuTimestamp, gpuTimestamp);
}
- (id)newIOFileHandleWithURL:(NSURL *)url error:(NSError **)error {
    return [[RDNA4IOFileHandle alloc] initWithDevice:self url:url
                                   compressionMethod:RDNA4IO_COMP_NONE
                                          compressed:NO error:error];
}
- (id)newIOFileHandleWithURL:(NSURL *)url compressionMethod:(NSInteger)method error:(NSError **)error {
    return [[RDNA4IOFileHandle alloc] initWithDevice:self url:url
                                   compressionMethod:method
                                          compressed:YES error:error];
}
- (id)newIOHandleWithURL:(NSURL *)url error:(NSError **)error {
    return [self newIOFileHandleWithURL:url error:error];
}
- (id)newIOHandleWithURL:(NSURL *)url compressionMethod:(NSInteger)method error:(NSError **)error {
    return [self newIOFileHandleWithURL:url compressionMethod:method error:error];
}
- (id)newIOCommandQueueWithDescriptor:(id)descriptor error:(NSError **)error {
    return [[RDNA4IOCommandQueue alloc] initWithDevice:self descriptor:descriptor error:error];
}
- (id)newResidencySetWithDescriptor:(id)descriptor error:(NSError **)error {
    return [[RDNA4ResidencySet alloc] initWithDevice:self descriptor:descriptor error:error];
}
- (NSUInteger)sparseTileSizeInBytes { return rdna4_device_sparse_tile_size_in_bytes(); }
- (NSUInteger)sparseTileSizeInBytesForSparsePageSize:(NSInteger)sparsePageSize {
    return rdna4_device_sparse_tile_size_for_page_size(sparsePageSize);
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount {
    return rdna4_device_sparse_tile_size(textureType, pixelFormat, sampleCount);
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount
                          sparsePageSize:(NSInteger)sparsePageSize {
    return rdna4_device_sparse_tile_size_with_page_size(textureType, pixelFormat, sampleCount, sparsePageSize);
}
- (void)convertSparsePixelRegions:(const MTLRegion *)pixelRegions
                    toTileRegions:(MTLRegion *)tileRegions
                     withTileSize:(MTLSize)tileSize
                    alignmentMode:(MTLSparseTextureRegionAlignmentMode)mode
                       numRegions:(NSUInteger)numRegions {
    rdna4_device_convert_sparse_pixel_regions(pixelRegions, tileRegions, tileSize, mode, numRegions);
}
- (void)convertSparseTileRegions:(const MTLRegion *)tileRegions
                  toPixelRegions:(MTLRegion *)pixelRegions
                    withTileSize:(MTLSize)tileSize
                      numRegions:(NSUInteger)numRegions {
    rdna4_device_convert_sparse_tile_regions(tileRegions, pixelRegions, tileSize, numRegions);
}
- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)d {
    return rdna4_rt_device_sizes(self, d);
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size {
    return rdna4_rt_device_new_with_size(self, size);
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d {
    return rdna4_rt_device_new_with_descriptor(self, d);
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size {
    return rdna4_rt_device_heap_as_size_align_with_size(self, size);
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithDescriptor:(MTLAccelerationStructureDescriptor *)d {
    return rdna4_rt_device_heap_as_size_align_with_descriptor(self, d);
}
- (void)getDefaultSamplePositions:(MTLSamplePosition *)positions count:(NSUInteger)count {
    if (!positions) return;
    static const MTLSamplePosition p1[1] = { { 0.5f, 0.5f } };
    static const MTLSamplePosition p2[2] = { { 0.75f, 0.75f }, { 0.25f, 0.25f } };
    static const MTLSamplePosition p4[4] = { { 0.375f, 0.125f }, { 0.875f, 0.375f }, { 0.125f, 0.625f }, { 0.625f, 0.875f } };
    static const MTLSamplePosition p8[8] = {
        { 0.5625f, 0.3125f }, { 0.4375f, 0.6875f }, { 0.8125f, 0.5625f }, { 0.3125f, 0.1875f },
        { 0.1875f, 0.8125f }, { 0.0625f, 0.4375f }, { 0.6875f, 0.9375f }, { 0.9375f, 0.0625f }
    };
    const MTLSamplePosition *src = count == 1 ? p1 : count == 2 ? p2 : count == 4 ? p4 : count == 8 ? p8 : NULL;
    if (src) memcpy(positions, src, count * sizeof(*positions));
}
- (id)newGLDrawable {
    rdna4_gl_surfaces_install();
    return [GarnetGLDrawable new];
}
- (int)getSurfaceMode:(unsigned long long *)mode width:(unsigned *)width
               height:(unsigned *)height forId:(unsigned)sid {
    pthread_mutex_lock(&rdna4_gl_mu);
    const rdna4gl_slot *g = rdna4gl_find_by_sid(&rdna4_gl_surfaces, sid);
    if (!g) {
        pthread_mutex_unlock(&rdna4_gl_mu);
        return kIOReturnNotFound;
    }
    if (mode) *mode = 0ULL;
    if (width) *width = g->width;
    if (height) *height = g->height;
    pthread_mutex_unlock(&rdna4_gl_mu);
    return 0;
}

// ---- 10b: queues ----
// -[_MTLCommandQueue dealloc] calls [_dev _purgeDevice] -> MTLIOAccelCommandBufferStoragePoolPurge on pools our
// device never created (SEGV in os_unfair_lock_lock, seen. We own no IOAccel pools: nothing to purge.
- (void)_purgeDevice { RDNA4LOG("_purgeDevice (no IOAccel pools; skipped)"); }

- (id)rdna4NewQueue:(id)desc {
    NSError *err = nil;
    RDNA4CommandQueue *q = [[RDNA4CommandQueue alloc] initWithDevice:self descriptor:desc error:&err];
    if (!q) RDNA4LOG_ERR("newCommandQueue: failed: %s", err.localizedDescription.UTF8String);
    return q;
}
- (id)newCommandQueue { RDNA4LOG("newCommandQueue"); return [self rdna4NewQueue:nil]; }
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)n { (void)n; RDNA4LOG("newCommandQueueWithMaxCommandBufferCount:"); return [self rdna4NewQueue:nil]; }
- (id)newCommandQueueWithDescriptor:(id)d { RDNA4LOG("newCommandQueueWithDescriptor:"); return [self rdna4NewQueue:d]; }

// ---- 10d: pipeline creation from the SPIR-V cache; a miss dumps the AIR and returns an NSError (all four forms;
// MTLCompiler is nil on _MTLDevice, F1) ----
- (id)rdna4NewPipeline:(MTLRenderPipelineDescriptor *)d options:(NSUInteger)opts error:(NSError **)error {
    if (error) *error = nil;
    NSError *e = nil;
    RDNA4_LK_SCOPE;   // build 18 (P3): the link contexts live for this creation only
    rdna4x_linkage_render(d);   // bundle 14 (section 3): one LINKAGE IGNORED line per pipeline whose descriptor links functions
    RDNA4RenderPipelineState *p = [[RDNA4RenderPipelineState alloc] initWithDevice:self descriptor:d options:opts noFallback:NO error:&e];
    if (p) return p;
    if (e.code == 41 && rdna4x_active()) RDNA4LOG("render pipeline: not in the bundle's spvcache (%s); the in-process translation was already tried for its functions", e.localizedDescription.UTF8String);   // build 16 (P4)
    else RDNA4LOG_ERR("pipeline creation failed: %s", e.localizedDescription.UTF8String);
    if (error) *error = [e copy];
    return nil;
}
- (id)rdna4NewPipeline:(MTLRenderPipelineDescriptor *)d error:(NSError **)error {
    return [self rdna4NewPipeline:d options:0 error:error];
}
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)error {
    RDNA4LOG("newRenderPipelineStateWithDescriptor:error:");
    return [self rdna4NewPipeline:d error:error];
}
- (id)rdna4NewPipeline:(MTLRenderPipelineDescriptor *)d options:(NSUInteger)opts reflection:(MTLRenderPipelineReflection **)refl error:(NSError **)error {
    if (error) *error = nil;
    if (refl) *refl = nil;
    RDNA4RenderPipelineState *pipeline = [self rdna4NewPipeline:d options:opts error:error];
    if (!pipeline || !(opts & 3u)) return pipeline;   // BindingInfo | BufferTypeInfo
    NSData *vertex = rdna4_function_reflection_data(d.vertexFunction);
    NSData *fragment = d.fragmentFunction ? rdna4_function_reflection_data(d.fragmentFunction) : nil;
    Class factory = NSClassFromString(@"MTLRenderPipelineReflectionInternal");
    MTLRenderPipelineReflection *reflection = nil;
    if (vertex && (!d.fragmentFunction || fragment) && [factory instancesRespondToSelector:@selector(initWithVertexData:fragmentData:serializedVertexDescriptor:device:options:flags:)])
        reflection = [[factory alloc] initWithVertexData:vertex fragmentData:fragment serializedVertexDescriptor:[d.vertexDescriptor newSerializedDescriptor]
            device:self options:opts flags:(RDNA4ReflectionFlags){0}];
    else if (rdna4_fn_is_glir(d.vertexFunction) || (d.fragmentFunction && rdna4_fn_is_glir(d.fragmentFunction)))
        reflection = rdna4_glir_render_reflection(d.vertexFunction, d.fragmentFunction, error);
    if (!reflection) {
        if (error && !*error) *error = rdna4_err(102, @"Render function reflection is unavailable");
        return nil;
    }
    if (!rdna4_argument_reflection(d.vertexFunction, rdna4nc_stage_arguments(reflection, RDNA4NC_VERTEX)) ||
        (d.fragmentFunction && !rdna4_argument_reflection(d.fragmentFunction, rdna4nc_stage_arguments(reflection, RDNA4NC_FRAGMENT)))) {
        if (error) *error = rdna4_err(102, @"Render argument pointer reflection does not match its encoded layout");
        return nil;
    }
    [pipeline rdna4SetReflection:reflection];
    if (refl) *refl = reflection;
    return pipeline;
}
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(NSUInteger)opts reflection:(MTLRenderPipelineReflection **)refl error:(NSError **)error {
    RDNA4LOG("newRenderPipelineStateWithDescriptor:options:reflection:error:");
    return [self rdna4NewPipeline:d options:opts reflection:refl error:error];
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d completionHandler:(void (^)(id, NSError *))h {
    if (!h) return;
    MTLRenderPipelineDescriptor *saved = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ @autoreleasepool {
        NSError *e = nil; id p = [self rdna4NewPipeline:saved error:&e]; h(p, e);
    }});
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(NSUInteger)opts completionHandler:(void (^)(id, id, NSError *))h {
    if (!h) return;
    MTLRenderPipelineDescriptor *saved = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ @autoreleasepool {
        NSError *e = nil; MTLRenderPipelineReflection *r = nil;
        id p = [self rdna4NewPipeline:saved options:opts reflection:&r error:&e]; h(p, r, e);
    }});
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(id)d options:(NSUInteger)opts reflection:(MTLRenderPipelineReflection **)refl error:(NSError **)error {
    RDNA4LOG("newRenderPipelineStateWithMeshDescriptor:options:reflection:error:");
    return (id<MTLRenderPipelineState>)rdna4_mesh_device_new_pipeline(self, d, opts, refl, error);
}
- (void)newRenderPipelineStateWithMeshDescriptor:(id)d options:(NSUInteger)opts completionHandler:(void (^)(id, id, NSError *))h {
    RDNA4LOG("newRenderPipelineStateWithMeshDescriptor:options:completionHandler:");
    rdna4_mesh_device_new_pipeline_async(self, d, opts, h);
}

// Diagnostic: name any selector Metal sends that we (and our superclasses) do not implement, before the
// standard exception. Seen: -[_MTLDevice initLimits] -> doesNotRecognizeSelector.
- (void)doesNotRecognizeSelector:(SEL)sel {
    os_log_error(rdna4_oslog(), "GarnetMetal: UNRECOGNIZED selector %{public}s", sel_getName(sel));
    if (!RDNA4_RELEASE || rdna4_verbose_log())
        NSLog(@"GarnetMetal: UNRECOGNIZED selector %s", sel_getName(sel));
    [super doesNotRecognizeSelector:sel];
}

GARNET_INTERNAL_EXTERN void rdna4_maybe_attach_video_bridge(void);

- (instancetype)initWithAcceleratorPort:(uint32_t)port {
    if (!RDNA4_RELEASE || rdna4_verbose_log()) {
        os_log(rdna4_oslog(), "GarnetMetal: initWithAcceleratorPort 0x%x", port);
        NSLog(@"GarnetMetal: initWithAcceleratorPort 0x%x", port);
    }
    const char *why = rdna4_admit(port);   // 11b: process filter, kill file, Ready, crash counter
    self = [super initWithAcceleratorPort:port];
    if (why) {
        // Declining BEFORE the base init crashed (measured: the un-initialised object is released by ARC and
        // -[_MTLDevice dealloc] -> dispatch_release(NULL) SEGVs), so the base init runs first and the object is then
        // dropped: ARC releases the fully initialised self and Metal sees nil.
        RDNA4LOG_WARN("initWithAcceleratorPort 0x%x DECLINED in %s (pid %d): %s", port, getprogname(), getpid(), why);
        return nil;
    }
    if (self) {
        _rdna4AcceleratorPort = port;
        (void)IORegistryEntryGetRegistryEntryID((io_registry_entry_t)port, &_rdna4RegistryID);
        _rdna4Model = rdna4_model_name(port);
        _rdna4NativeMemory = rdna4_accel_memory(port);
        rdna4_argument_limit_prepare(&_rdna4NativeMemory);
    }
    if (!self) RDNA4LOG_ERR("initWithAcceleratorPort 0x%x -> nil", port);
    else if (rdna4_is_ws() || !RDNA4_RELEASE || rdna4_verbose_log()) RDNA4LOG_KEY("initWithAcceleratorPort 0x%x -> ok", port);
    if (self && rdna4_is_ws()) (void)rdna4_ca_sw_compat();
    if (self && rdna4_is_ws()) {
        uint32_t inheritedPort = ((uint32_t (*)(id, SEL))objc_msgSend)(
            self, sel_getUid("acceleratorPort"));
        rdna4_coredisplay_compat(inheritedPort);
    }
    if (self) rdna4_census_log();   // build 18: once per process that got a device
    if (self && !rdna4_is_ws()) rdna4_gl_surfaces_install();
    if (self && !rdna4_is_ws()) rdna4_maybe_attach_video_bridge();
    if (self && rdna4_is_ws() && !rdna4_acc_port) rdna4_acc_port = port;   // WindowServer reads the kernel's surface table directly from this accelerator port
    return self;
}

- (BOOL)supportLazyInitialization { return RDNA4_LAZY ? YES : NO; }

// System Profiler matches this name to the PCI model before any resource opens RADV.
- (NSString *)name { return _rdna4Model ?: [NSString stringWithUTF8String:rdna4dc_fallback().name]; }
- (NSString *)vendorName  { return @"AMD"; }
- (NSString *)familyName  { return @""; }
- (NSString *)productName { return [self name]; }
- (uint64_t)registryID { return _rdna4RegistryID; }
- (MTLDeviceLocation)location { return MTLDeviceLocationSlot; }
- (NSUInteger)locationNumber {
    CFTypeRef value = IORegistryEntrySearchCFProperty((io_registry_entry_t)_rdna4AcceleratorPort,
        kIOServicePlane, CFSTR("pcidebug"), kCFAllocatorDefault, kIORegistryIterateParents);
    if (!value) return 0;
    char path[128]; uint32_t slot = 0;
    if (CFGetTypeID(value) == CFStringGetTypeID() &&
        CFStringGetCString((CFStringRef)value, path, sizeof path, kCFStringEncodingUTF8))
        slot = rdna4sp_pci_location_number(path);
    CFRelease(value);
    return slot;
}
- (uint64_t)maxTransferRate {
    CFTypeRef value = IORegistryEntrySearchCFProperty((io_registry_entry_t)_rdna4AcceleratorPort,
        kIOServicePlane, CFSTR("IOPCIExpressLinkCapabilities"), kCFAllocatorDefault,
        kIORegistryIterateParents);
    uint64_t capabilities = 0, rate = 0;
    if (rdna4_number_u64(value, &capabilities)) rate = rdna4sp_pcie_rate(capabilities);
    if (value) CFRelease(value);
    return rate;
}

- (NSUInteger)maxArgumentBufferSamplerCount {
    uint32_t limit = 0;
    if (!rdna4_is_ws() &&
        rdna4_argument_limit_snapshot_public_limit(&RDNA4ALS, &limit) ==
            RDNA4_ARGUMENT_LIMIT_RESULT_OK)
        return (NSUInteger)limit;

    /*
     * A missing/incompatible export has no authoritative device-wide value.
     * Preserve the pre-existing MTLIOAccelDevice contract instead of
     * publishing a temporary 0/1/16/31/96/128 value that changes after open.
     */
    RDNA4_ONCE("maxArgumentBufferSamplerCount: immutable source unavailable; preserving the superclass Tier1 value");
    Class sc = [MTLIOAccelDevice class];
    if ([sc instancesRespondToSelector:_cmd]) {
        struct objc_super sup = { self, sc };
        return ((NSUInteger (*)(struct objc_super *, SEL))objc_msgSendSuper)(
            &sup, _cmd);
    }
    [self doesNotRecognizeSelector:_cmd];
    return 0;
}

// featureProfile: -[AppleParavirtDevice featureProfile] (pvm.x86 0xacc3) is `mov eax,0x2710; ret` = 10000 (CONFIRMED).
- (NSUInteger)featureProfile { return 10000; }
// llvmVersion: pvm.x86 0xb04f `mov eax,0x7d17` = 32023 (CONFIRMED).
- (int)llvmVersion { return 0x7d17; }
// OpenCL / AppleMetalOpenGLRenderer FP capability masks:
// CL_FP_DENORM | CL_FP_INF_NAN | CL_FP_ROUND_TO_NEAREST | CL_FP_ROUND_TO_ZERO | CL_FP_ROUND_TO_INF | CL_FP_FMA.
- (uint64_t)singleFPConfig { return 0x3Full; }
- (uint64_t)doubleFPConfig { return 0x3Full; }

#if RDNA4_9D
GARNET_INTERNAL_EXTERN BOOL rdna4_mtl4_commands_available(NSError **error);
- (BOOL)supportsFamily:(NSInteger)family {
    // Mac1..2, Common1..3, MacCatalyst1..2, and Metal3 -> YES; Metal4 -> YES by default for non-WindowServer with live Vulkan 1.4 (GARNET_METAL4=0 disables); Apple1..10 stay NO.
    const int ws = rdna4_is_ws() ? 1 : 0;
    const int metal4 = (family == RDNA4G_FAMILY_METAL4 && !ws && rdna4_mtl4_commands_available(NULL)) ? 1 : 0;
    return rdna4g_supports_family_ex((long)family, ws, metal4) ? YES : NO;
}
- (BOOL)supportsFeatureSet:(NSUInteger)featureSet { return rdna4g_supports_feature_set((unsigned long)featureSet) ? YES : NO; }
- (BOOL)deviceSupportsFeatureSet:(NSUInteger)featureSet { return [self supportsFeatureSet:featureSet]; }
// Tier 2 argument buffers (MTLArgumentBuffersTier2 == 1) for applications; WindowServer keeps the base class's answer.
- (NSUInteger)argumentBuffersSupport {
    if (rdna4_is_ws()) {   // the base class's answer, as before build 6 (it is not in our private header, so ask the runtime)
        Class sc = [MTLIOAccelDevice class];
        if ([sc instancesRespondToSelector:@selector(argumentBuffersSupport)]) {
            struct objc_super sup = { self, sc };
            return ((NSUInteger (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(argumentBuffersSupport));
        }
    }
    return (NSUInteger)RDNA4G_ARGBUF_TIER2; }
- (NSUInteger)maxBufferLength                { return (NSUInteger)[self rdna4MemoryCaps].buffer_length; }
- (uint64_t)recommendedMaxWorkingSetSize     { return [self rdna4MemoryCaps].working_set; }
- (uint64_t)dedicatedMemorySize {
    rdna4dc_caps caps = [self rdna4MemoryCaps];
    return rdna4dc_dedicated_memory_size(&_rdna4NativeMemory, &caps);
}
- (BOOL)hasUnifiedMemory { return NO; }
- (BOOL)isHeadless       { return rdna4_headless(_rdna4AcceleratorPort); }
- (BOOL)isLowPower       { return NO; }
- (BOOL)isRemovable      { return NO; }
#endif

- (rdna4dc_caps)rdna4MemoryCaps {
    if (atomic_load_explicit(&rdna4_caps_ready, memory_order_acquire)) return RDNA4Caps;
    return rdna4dc_from_native_memory(&_rdna4NativeMemory, rdna4_is_ws());
}
- (rdna4_gather_caps)rdna4GatherCaps { return rdna4_device_gather_caps(); }

@end
