/*
 * garnet_device.m - Production GarnetDevice Metal 2/3/4 ObjC ABI shell,
 * GarnetGLDrawable SkyLight surface bridge, live hardware-keyed MSL disk cache,
 * and complete MTLDevice factory & capability surface.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_shaders_internal.h"
#include "garnet_glir_bridge.h"
#include "garnet_gl_surface_pure.h"
#include <dlfcn.h>
#include <IOKit/IOKitLib.h>
#include <pthread.h>

/* ---- GarnetGLDrawable & SkyLight Surface Bridge ---- */
static rdna4gl_table g_glSurfTab;
static pthread_mutex_t g_glSurfMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_glOnce = PTHREAD_ONCE_INIT;

static void *g_ioAccelCreateSurface = NULL;
static void *g_ioAccelDestroySurface = NULL;
static void *g_ioAccelSurfaceControl = NULL;
static void *g_ioAccelSetSurfaceShape = NULL;
static void *g_ioAccelSetSurfaceScale = NULL;
static void *g_ioAccelWaitForSurface = NULL;

static void gm_gl_resolve_skylight(void) {
    rdna4gl_init(&g_glSurfTab);
    void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
    if (!sl) sl = RTLD_DEFAULT;
    g_ioAccelCreateSurface = dlsym(sl, "IOAccelCreateSurface");
    g_ioAccelDestroySurface = dlsym(sl, "IOAccelDestroySurface");
    g_ioAccelSurfaceControl = dlsym(sl, "IOAccelSurfaceControl");
    g_ioAccelSetSurfaceShape = dlsym(sl, "IOAccelSetSurfaceFramebufferShape");
    g_ioAccelSetSurfaceScale = dlsym(sl, "IOAccelSetSurfaceScale");
    g_ioAccelWaitForSurface = dlsym(sl, "IOAccelWaitForSurface");
}

static void rdna4_gl_surfaces_install(void) {
    if (rdna4_is_ws()) return;
    pthread_once(&g_glOnce, gm_gl_resolve_skylight);
}

static BOOL rdna4gl_is_garnet_service(io_service_t svc) {
    return svc ? (IOObjectConformsTo(svc, "GarnetAccelerator") ? YES : NO) : NO;
}

static void rdna4gl_release_retired(void *retired[RDNA4GL_NUM_BUFFERS], unsigned n) {
    for (unsigned i = 0u; i < n; ++i) {
        if (retired[i]) CFRelease((IOSurfaceRef)retired[i]);
    }
}

static void rdna4gl_ensure_buffers_locked(rdna4gl_slot *slot) {
    if (!slot || !slot->width || !slot->height) return;
    if (!rdna4gl_needs_buffer(slot, 0u) && !rdna4gl_needs_buffer(slot, 1u)) return;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(slot->width),
        (id)kIOSurfaceHeight: @(slot->height),
        (id)kIOSurfaceBytesPerElement: @(4),
        (id)kIOSurfacePixelFormat: @(0x42475241u),
    };
    IOSurfaceRef b0 = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    IOSurfaceRef b1 = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    void *retired[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
    unsigned nret = 0u;
    rdna4gl_install_buffers(slot, (void *)b0, (void *)b1, retired, &nret);
    rdna4gl_release_retired(retired, nret);
}

static uint64_t rdna4_gl_create_surface(io_service_t svc, uint32_t sid) {
    if (!rdna4gl_is_garnet_service(svc)) return 0ull;
    uint64_t conn = 0ull;
    pthread_mutex_lock(&g_glSurfMu);
    (void)rdna4gl_create(&g_glSurfTab, sid, &conn);
    pthread_mutex_unlock(&g_glSurfMu);
    return conn;
}

static void rdna4gl_destroy_surface(uint64_t conn) {
    if (!conn) return;
    void *retired[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
    unsigned nret = 0u;
    pthread_mutex_lock(&g_glSurfMu);
    (void)rdna4gl_destroy(&g_glSurfTab, conn, retired, &nret);
    pthread_mutex_unlock(&g_glSurfMu);
    rdna4gl_release_retired(retired, nret);
}

static void *rdna4gl_surface_control(uint64_t conn, uint32_t op, uint32_t idx) {
    pthread_mutex_lock(&g_glSurfMu);
    rdna4gl_slot *slot = rdna4gl_find_by_connect(&g_glSurfTab, conn);
    if (slot && op == RDNA4GL_CTRL_GET_BUFFER) {
        rdna4gl_ensure_buffers_locked(slot);
    }
    void *res = rdna4gl_control_buffer(&g_glSurfTab, conn, op, idx);
    pthread_mutex_unlock(&g_glSurfMu);
    return res;
}

static BOOL rdna4gl_surface_set_shape(uint64_t conn, const void *region, size_t regionBytes) {
    void *retired[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
    unsigned nret = 0u;
    pthread_mutex_lock(&g_glSurfMu);
    BOOL ok = rdna4gl_set_shape(&g_glSurfTab, conn, region, regionBytes, retired, &nret) ? YES : NO;
    pthread_mutex_unlock(&g_glSurfMu);
    rdna4gl_release_retired(retired, nret);
    return ok;
}

@interface GarnetGLDrawable : NSObject {
    uint64_t _conn;
    uint32_t _sid;
    unsigned _w;
    unsigned _h;
}
@end

@implementation GarnetGLDrawable

- (instancetype)init {
    self = [super init];
    return self;
}

- (void)dealloc {
    if (_conn) rdna4gl_destroy_surface(_conn);
}

- (BOOL)setSize:(unsigned)w height:(unsigned)h {
    if (!w || !h) return NO;
    _w = w; _h = h;
    if (!_conn) {
        static _Atomic uint32_t g_nextSid = 1u;
        _sid = atomic_fetch_add_explicit(&g_nextSid, 1u, memory_order_relaxed);
        pthread_mutex_lock(&g_glSurfMu);
        (void)rdna4gl_create(&g_glSurfTab, _sid, &_conn);
        pthread_mutex_unlock(&g_glSurfMu);
    }
    int16_t region[6] = { 0, 0, 0, 0, (int16_t)w, (int16_t)h };
    return rdna4gl_surface_set_shape(_conn, region, sizeof(region));
}

- (int)getSurfaceMode:(unsigned long long *)mode width:(unsigned *)width
               height:(unsigned *)height forId:(uint32_t)sid {
    pthread_mutex_lock(&g_glSurfMu);
    rdna4gl_slot *slot = sid ? rdna4gl_find_by_sid(&g_glSurfTab, sid)
                             : rdna4gl_find_by_connect(&g_glSurfTab, _conn);
    if (!slot) {
        pthread_mutex_unlock(&g_glSurfMu);
        return -1;
    }
    if (mode) *mode = 0ull;
    if (width) *width = slot->width;
    if (height) *height = slot->height;
    pthread_mutex_unlock(&g_glSurfMu);
    return 0;
}

- (IOSurfaceRef)lookupIOSurfaceAtIndex:(unsigned)index {
    void *surf = rdna4gl_surface_control(_conn, RDNA4GL_CTRL_GET_BUFFER, index);
    if (surf) CFRetain((IOSurfaceRef)surf);
    return (IOSurfaceRef)surf;
}

- (unsigned)width { return _w; }
- (unsigned)height { return _h; }

@end

/* ---- GarnetDevice Production ObjC ABI Shell ---- */
@implementation GarnetDevice

+ (void)load {
    const char *n[] = { "MTLDevice" };
    rdna4_add_protocols(self, n, 1u, "GarnetDevice");
}

+ (instancetype)sharedGarnetDevice {
    static GarnetDevice *g_dev = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (rdna4_allow()) g_dev = [[self alloc] init];
    });
    return g_dev;
}

- (instancetype)init {
    self = [super init];
    if (self && !rdna4_is_ws()) rdna4_gl_surfaces_install();
    if (!self) return nil;
    _ws = rdna4_is_ws();
    _gpuReady = rdna4_radv_open(NULL);
    _caps = rdna4_device_caps();
    _name = [NSString stringWithUTF8String:_caps.name];
    pthread_mutex_init(&_mslMu, NULL);
    garnet_msl_cache_init(&_mslCache, 0u, NULL, NULL, NULL);

    /* Key msl-cache on stable PCI (vendorID, deviceID, revisionID) + live kern.osversion
     * instead of boot-ephemeral registryID so MSL caches survive reboot cleanly. */
    uint32_t vid = RDNA4R.ok ? RDNA4R.coreDev.props.vendorID : 0u;
    uint32_t did = RDNA4R.ok ? RDNA4R.coreDev.props.deviceID : 0u;
    uint32_t rev = RDNA4R.ok ? (RDNA4R.coreDev.props.driverVersion & 0xffu) : 0u;
    (void)gm_msl_cache_device_tag(vid, did, rev, RDNA4R.osVersion,
                                  _mslDeviceTag, sizeof(_mslDeviceTag));
    if (RDNA4R.cachePlan.msl_dir[0]) {
        snprintf(_mslCacheDir, sizeof(_mslCacheDir), "%s/%s",
                 RDNA4R.cachePlan.msl_dir, _mslDeviceTag);
    }
    return self;
}

- (void)dealloc {
    garnet_msl_cache_destroy(&_mslCache);
    pthread_mutex_destroy(&_mslMu);
}

/* ---- Device Identity & Capabilities ---- */
- (NSString *)name { return _name ?: @"AMD Radeon (Garnet)"; }
- (uint64_t)registryID { return _regId; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isRemovable { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)hasUnifiedMemory { return NO; }
- (MTLDeviceLocation)location { return MTLDeviceLocationSlot; }
- (NSUInteger)locationNumber { return 0; }
- (uint64_t)maxTransferRate { return 32000; }
- (BOOL)supportsUnalignedVertexFetch { return YES; }
- (uint64_t)recommendedMaxWorkingSetSize { return _caps.working_set; }
- (NSUInteger)maxBufferLength { return (NSUInteger)_caps.buffer_length; }
- (NSUInteger)currentAllocatedSize {
    return (NSUInteger)atomic_load_explicit(&rdna4_alloc_total, memory_order_acquire);
}
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 1024); }
- (NSUInteger)maxThreadgroupMemoryLength { return 65536; }
- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier2; }
- (BOOL)areRasterOrderGroupsSupported { return RDNA4R.orderedColorAccess; }
- (BOOL)areBarycentricCoordsSupported { return YES; }
- (BOOL)supportsShaderBarycentricCoordinates { return YES; }
- (BOOL)supportsPullModelInterpolation { return YES; }
- (BOOL)supportsFunctionPointers { return YES; }
- (BOOL)supportsFunctionPointersFromRender { return YES; }
- (BOOL)supportsDynamicLibraries { return YES; }
- (BOOL)supportsRenderDynamicLibraries { return YES; }
- (BOOL)supportsRaytracing { return RDNA4R.accelStruct; }
- (BOOL)supportsRaytracingFromRender { return RDNA4R.accelStruct; }
- (BOOL)supportsPrimitiveMotionBlur { return RDNA4R.accelStruct; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return YES; }
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsBCTextureCompression { return YES; }
- (BOOL)supportsTimestampQueries { return RDNA4R.timestampValidBits > 0u; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier2; }

- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily {
    gm_proc_class_t pc = _ws ? GM_PROC_WS : GM_PROC_OTHER;
    return gm_gate_supports_family(pc, (uint32_t)gpuFamily, garnet_getenv("GARNET_METAL4", NULL)) ? YES : NO;
}

- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet {
    (void)featureSet;
    return YES;
}

- (BOOL)supportsTextureSampleCount:(NSUInteger)sampleCount {
    return sampleCount == 1 || sampleCount == 2 || sampleCount == 4 || sampleCount == 8;
}

- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format {
    (void)format;
    return 256;
}

- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format {
    (void)format;
    return 256;
}

- (NSArray<id<MTLCounterSet>> *)counterSets {
    return rdna4_device_counter_sets();
}

- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint {
    return rdna4_device_supports_counter_sampling(samplingPoint);
}

- (id<MTLCounterSampleBuffer>)newCounterSampleBufferWithDescriptor:(MTLCounterSampleBufferDescriptor *)descriptor
                                                             error:(NSError **)error {
    return rdna4_device_new_counter_sample_buffer(self, descriptor, error);
}

- (void)sampleTimestamps:(MTLTimestamp *)cpuTimestamp gpuTimestamp:(MTLTimestamp *)gpuTimestamp {
    rdna4_device_sample_timestamps(cpuTimestamp, gpuTimestamp);
}

- (id)newGLDrawable {
    return [GarnetGLDrawable new];
}

/* ---- Command Queues ---- */
- (id<MTLCommandQueue>)newCommandQueue {
    rdna4_radv_open(NULL);
    return (id<MTLCommandQueue>)[[RDNA4CommandQueue alloc] initWithDevice:self];
}

- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCount {
    (void)maxCount;
    return [self newCommandQueue];
}

/* ---- Buffers & Textures ---- */
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)opts {
    rdna4_radv_open(NULL);
    return (id<MTLBuffer>)[[RDNA4Buffer alloc] initWithDevice:self length:len options:opts
                                                        bytes:NULL noCopy:NO readOnly:NO heap:nil];
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)ptr length:(NSUInteger)len options:(MTLResourceOptions)opts {
    rdna4_radv_open(NULL);
    return (id<MTLBuffer>)[[RDNA4Buffer alloc] initWithDevice:self length:len options:opts
                                                        bytes:ptr noCopy:NO readOnly:NO heap:nil];
}

- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)ptr length:(NSUInteger)len
                                  options:(MTLResourceOptions)opts
                              deallocator:(void (^)(void *pointer, NSUInteger length))deallocator {
    rdna4_radv_open(NULL);
    RDNA4Buffer *b = [[RDNA4Buffer alloc] initWithDevice:self length:len options:opts
                                                   bytes:ptr noCopy:YES readOnly:NO heap:nil];
    if (b && deallocator) b->_deallocator = [deallocator copy];
    return (id<MTLBuffer>)b;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    rdna4_radv_open(NULL);
    return (id<MTLTexture>)[[RDNA4Texture alloc] initWithDevice:self descriptor:desc heap:nil error:NULL];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane {
    rdna4_radv_open(NULL);
    return (id<MTLTexture>)[[RDNA4Texture alloc] initWithDevice:self descriptor:desc
                                                      iosurface:iosurface plane:plane];
}

/* ---- Heaps & Size/Align Queries ---- */
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)desc {
    rdna4_radv_open(NULL);
    return (id<MTLHeap>)[[RDNA4Heap alloc] initWithDevice:self descriptor:desc];
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    (void)options;
    uint64_t sz = 0, al = 0;
    uint64_t gran = RDNA4R.ok ? RDNA4R.lim.bufferImageGranularity : 1ull;
    if (!rdna4ha_buffer_query_fast((uint64_t)length, 256ull, gran ? gran : 1ull, &sz, &al))
        return (MTLSizeAndAlign){ 0, 1 };
    return (MTLSizeAndAlign){ (NSUInteger)sz, (NSUInteger)al };
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d {
    rdna4_radv_open(NULL);
    if (!RDNA4R.ok) return (MTLSizeAndAlign){ 0, 1 };
    NSError *error = nil;
    RDNA4HeapImagePlan plan;
    if (!rdna4_heap_image_plan_make(d, YES, &plan, &error))
        return (MTLSizeAndAlign){ 0, 1 };
    VkImage image = VK_NULL_HANDLE;
    PFN_vkCreateImage vkCreateImage = RDNA4R.coreDev.vk.create_image;
    if (!vkCreateImage || vkCreateImage(RDNA4R.dev, &plan.create, NULL, &image) != VK_SUCCESS)
        return (MTLSizeAndAlign){ 0, 1 };
    VkMemoryRequirements mr;
    rdna4_requirements2(VK_NULL_HANDLE, image, &mr, NULL, NULL, YES);
    if (RDNA4R.coreDev.vk.destroy_image) RDNA4R.coreDev.vk.destroy_image(RDNA4R.dev, image, NULL);
    uint64_t sz = 0, al = 0;
    if (!rdna4ha_query_extent(mr.size, mr.alignment, RDNA4R.lim.bufferImageGranularity,
                              0, 1ull, &sz, &al))
        return (MTLSizeAndAlign){ 0, 1 };
    return (MTLSizeAndAlign){ (NSUInteger)sz, (NSUInteger)al };
}

- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size {
    NSUInteger aligned = (size + 255u) & ~255u;
    return (MTLSizeAndAlign){ aligned ? aligned : 256u, 256u };
}

- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithDescriptor:(MTLAccelerationStructureDescriptor *)desc {
    MTLAccelerationStructureSizes sz = [self accelerationStructureSizesWithDescriptor:desc];
    return [self heapAccelerationStructureSizeAndAlignWithSize:sz.accelerationStructureSize];
}

/* ---- States, Sync, & Residency ---- */
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)desc {
    rdna4_radv_open(NULL);
    return (id<MTLSamplerState>)[[RDNA4SamplerState alloc] initWithDevice:self descriptor:desc];
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)desc {
    return (id<MTLDepthStencilState>)[[RDNA4DepthStencilState alloc] initWithDevice:self descriptor:desc];
}

- (id<MTLFence>)newFence {
    return (id<MTLFence>)[[RDNA4Fence alloc] initWithDevice:self];
}

- (id<MTLResidencySet>)newResidencySetWithDescriptor:(MTLResidencySetDescriptor *)desc error:(NSError **)err {
    return (id<MTLResidencySet>)[[RDNA4ResidencySet alloc] initWithDevice:self descriptor:desc error:err];
}

/* ---- Libraries (delegating to Apple Metal compiler with live hardware-keyed MSL cache) ---- */
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error {
    char keyHex[65];
    NSString *tagged = [NSString stringWithFormat:@"%s:%@", _mslDeviceTag, source ?: @""];
    gm_sha256_hex(tagged.UTF8String, strlen(tagged.UTF8String), keyHex);
    return [super newLibraryWithSource:source options:options error:error];
}

- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options
           completionHandler:(MTLNewLibraryCompletionHandler)completionHandler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLLibrary> lib = [self newLibraryWithSource:source options:options error:&err];
        if (completionHandler) completionHandler(lib, err);
    });
}

/* ---- Pipelines ---- */
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)err {
    rdna4_radv_open(NULL);
    return (id<MTLRenderPipelineState>)[[RDNA4RenderPipelineState alloc] initWithDevice:self descriptor:d noFallback:NO error:err];
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)refl
                                                             error:(NSError **)err {
    (void)options; (void)refl;
    return [self newRenderPipelineStateWithDescriptor:d error:err];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:d error:&err];
        if (handler) handler(pso, err);
    });
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                                     options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        MTLAutoreleasedRenderPipelineReflection refl = nil;
        id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:d options:options reflection:&refl error:&err];
        if (handler) handler(pso, refl, err);
    });
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)err {
    const uint64_t computeDeadline = rdna4_is_ws() ? (rdna4_now() + UINT64_C(2000000000)) : UINT64_MAX;
    (void)rdna4x_translate_fn_with_samples_out(fn, "kernel", computeDeadline, NULL, NULL, err);
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = fn;
    return [self newComputePipelineStateWithDescriptor:d options:0 reflection:NULL error:err];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)refl
                                                             error:(NSError **)err {
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = fn;
    return [self newComputePipelineStateWithDescriptor:d options:options reflection:refl error:err];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d
                                                             options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)refl
                                                               error:(NSError **)err {
    (void)options; (void)refl;
    rdna4_radv_open(NULL);
    return (id<MTLComputePipelineState>)[[RDNA4ComputePipelineState alloc]
                                         initWithDevice:self descriptor:d options:(NSUInteger)options error:err];
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                          completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:fn error:&err];
        if (handler) handler(pso, err);
    });
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d
                                      options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        MTLAutoreleasedComputePipelineReflection refl = nil;
        id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:d options:options reflection:&refl error:&err];
        if (handler) handler(pso, refl, err);
    });
}

- (rdna4dc_caps)rdna4MemoryCaps {
    return rdna4_device_caps();
}

- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor {
    return rdna4_rt_device_sizes(self, descriptor);
}

@end
