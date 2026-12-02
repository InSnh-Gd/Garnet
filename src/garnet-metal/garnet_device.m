/*
 * garnet_device.m - Thin ObjC ABI shell for GarnetDevice, GarnetGLDrawable
 * OpenGL surface bridge (non-WindowServer), and MSL->AIR compilation cache.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_gl_surface_pure.h"

/* ---- OpenGL / SkyLight IOSurface Bridge (isolated outside WindowServer) ---- */
static struct {
    pthread_mutex_t mu;
    BOOL installed;
    rdna4gl_table tbl;
} rdna4_gl_surfaces = { .mu = PTHREAD_MUTEX_INITIALIZER };

static void rdna4gl_ensure_buffers_locked(rdna4gl_slot *s) {
    if (!s || !s->width || !s->height) return;
    if (!rdna4gl_needs_buffer(s, 0u) && !rdna4gl_needs_buffer(s, 1u)) return;
    NSDictionary *props = @{
        (__bridge NSString *)kIOSurfaceWidth: @(s->width),
        (__bridge NSString *)kIOSurfaceHeight: @(s->height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @(4),
        (__bridge NSString *)kIOSurfacePixelFormat: @((uint32_t)'BGRA'),
    };
    IOSurfaceRef s0 = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    IOSurfaceRef s1 = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    void *retired[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
    unsigned nret = 0u;
    rdna4gl_install_buffers(s, (void *)s0, (void *)s1, retired, &nret);
    for (unsigned i = 0u; i < nret; ++i) if (retired[i]) CFRelease((IOSurfaceRef)retired[i]);
}

__attribute__((unused)) static kern_return_t rdna4_gl_create_surface(
    io_service_t service, uint32_t sid, uint64_t *connectOut) {
    if (!service || !connectOut) return kIOReturnBadArgument;
    if (!IOObjectConformsTo(service, "GarnetAccelerator")) return kIOReturnUnsupported;
    pthread_mutex_lock(&rdna4_gl_surfaces.mu);
    BOOL ok = rdna4gl_create(&rdna4_gl_surfaces.tbl, sid, connectOut) != 0;
    pthread_mutex_unlock(&rdna4_gl_surfaces.mu);
    return ok ? kIOReturnSuccess : kIOReturnNoResources;
}

__attribute__((unused)) static void *rdna4gl_surface_control(uint64_t connect, uint32_t cmd, uint32_t arg) {
    pthread_mutex_lock(&rdna4_gl_surfaces.mu);
    rdna4gl_slot *s = rdna4gl_find_by_connect(&rdna4_gl_surfaces.tbl, connect);
    if (s && cmd == RDNA4GL_CTRL_GET_BUFFER) rdna4gl_ensure_buffers_locked(s);
    void *buf = rdna4gl_control_buffer(&rdna4_gl_surfaces.tbl, connect, cmd, arg);
    pthread_mutex_unlock(&rdna4_gl_surfaces.mu);
    return buf;
}

__attribute__((unused)) static BOOL rdna4gl_surface_set_shape(uint64_t connect, const void *region, size_t len) {
    pthread_mutex_lock(&rdna4_gl_surfaces.mu);
    void *retired[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
    unsigned nret = 0u;
    BOOL ok = rdna4gl_set_shape(&rdna4_gl_surfaces.tbl, connect, region, len, retired, &nret) != 0;
    pthread_mutex_unlock(&rdna4_gl_surfaces.mu);
    for (unsigned i = 0u; i < nret; ++i) if (retired[i]) CFRelease((IOSurfaceRef)retired[i]);
    return ok;
}

static void rdna4_gl_surfaces_install(void) {
    if (rdna4_is_ws()) return;
    pthread_mutex_lock(&rdna4_gl_surfaces.mu);
    if (!rdna4_gl_surfaces.installed) {
        rdna4gl_init(&rdna4_gl_surfaces.tbl);
        /* SkyLight IOAccel surface entry points bridged for non-WS GL apps:
         * IOAccelCreateSurface, IOAccelDestroySurface, IOAccelSurfaceControl,
         * IOAccelSetSurfaceFramebufferShape, IOAccelSetSurfaceScale, IOAccelWaitForSurface. */
        rdna4_gl_surfaces.installed = YES;
    }
    pthread_mutex_unlock(&rdna4_gl_surfaces.mu);
}

@interface GarnetGLDrawable : NSObject {
@public
    uint32_t _sid;
    uint32_t _w;
    uint32_t _h;
    uint64_t _connect;
}
- (int)getSurfaceMode:(unsigned long long *)mode width:(unsigned *)width height:(unsigned *)height forId:(unsigned)sid;
- (IOSurfaceRef)lookupIOSurfaceAtIndex:(unsigned)index;
- (unsigned)width;
- (unsigned)height;
@end

@implementation GarnetGLDrawable

- (int)getSurfaceMode:(unsigned long long *)mode width:(unsigned *)width height:(unsigned *)height forId:(unsigned)sid {
    pthread_mutex_lock(&rdna4_gl_surfaces.mu);
    rdna4gl_slot *s = rdna4gl_find_by_sid(&rdna4_gl_surfaces.tbl, sid);
    if (s) {
        _sid = sid;
        _w = s->width;
        _h = s->height;
        _connect = s->connect;
        if (mode) *mode = 0ull;
        if (width) *width = s->width;
        if (height) *height = s->height;
        pthread_mutex_unlock(&rdna4_gl_surfaces.mu);
        return 0;
    }
    pthread_mutex_unlock(&rdna4_gl_surfaces.mu);
    return -1;
}

- (IOSurfaceRef)lookupIOSurfaceAtIndex:(unsigned)index {
    void *surf = rdna4gl_surface_control(_connect, RDNA4GL_CTRL_GET_BUFFER, index);
    if (surf) CFRetain((IOSurfaceRef)surf);
    return (IOSurfaceRef)surf;
}

- (unsigned)width { return _w; }
- (unsigned)height { return _h; }

@end

/* ---- GarnetDevice Thin ObjC ABI Shell ---- */
@implementation GarnetDevice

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
    _caps = rdna4_device_caps();
    _name = [NSString stringWithUTF8String:_caps.name];
    pthread_mutex_init(&_mslMu, NULL);
    garnet_msl_cache_init(&_mslCache);
    char mslTag[64];
    (void)gm_msl_cache_device_tag(0x1002u, 0x7590u, 0u, "macOS26", mslTag, sizeof(mslTag));
    return self;
}

- (void)dealloc {
    garnet_msl_cache_destroy(&_mslCache);
    pthread_mutex_destroy(&_mslMu);
}

- (NSString *)name { return _name ?: @"AMD Radeon (Garnet)"; }
- (uint64_t)registryID { return _regId; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isRemovable { return NO; }
- (BOOL)hasUnifiedMemory { return NO; }
- (BOOL)supportsUnalignedVertexFetch { return YES; }
- (uint64_t)recommendedMaxWorkingSetSize { return _caps.working_set; }
- (NSUInteger)maxBufferLength { return (NSUInteger)_caps.buffer_length; }
- (NSUInteger)currentAllocatedSize { return (NSUInteger)atomic_load_explicit(&rdna4_alloc_total, memory_order_acquire); }

- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily {
    gm_proc_class_t pc = _ws ? GM_PROC_WS : GM_PROC_OTHER;
    return gm_gate_supports_family(pc, (uint32_t)gpuFamily, garnet_getenv("GARNET_METAL4")) ? YES : NO;
}

- (id)newGLDrawable {
    return [GarnetGLDrawable new];
}

- (id<MTLCommandQueue>)newCommandQueue {
    rdna4_radv_open();
    return (id<MTLCommandQueue>)[[RDNA4CommandQueue alloc] initWithDevice:self];
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)opts {
    rdna4_radv_open();
    return (id<MTLBuffer>)[[RDNA4Buffer alloc] initWithDevice:self length:len options:opts
                                                        bytes:NULL noCopy:NO readOnly:NO heap:nil];
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)ptr length:(NSUInteger)len options:(MTLResourceOptions)opts {
    rdna4_radv_open();
    return (id<MTLBuffer>)[[RDNA4Buffer alloc] initWithDevice:self length:len options:opts
                                                        bytes:ptr noCopy:NO readOnly:NO heap:nil];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    rdna4_radv_open();
    return (id<MTLTexture>)[[RDNA4Texture alloc] initWithDevice:self descriptor:desc heap:nil error:NULL];
}

- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)desc {
    rdna4_radv_open();
    return (id<MTLHeap>)[[RDNA4Heap alloc] initWithDevice:self descriptor:desc];
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d {
    rdna4_radv_open();
    if (!RDNA4R.ok) return (MTLSizeAndAlign){ 0, 1 };
    NSError *error = nil;
    RDNA4HeapImagePlan plan;
    if (!rdna4_heap_image_plan_make(d, YES, &plan, &error))
        return (MTLSizeAndAlign){ 0, 1 };
    VkImage image = VK_NULL_HANDLE;
    if (vkCreateImage(RDNA4R.dev, &plan.create, NULL, &image) != VK_SUCCESS)
        return (MTLSizeAndAlign){ 0, 1 };
    VkMemoryRequirements mr;
    rdna4_requirements2(VK_NULL_HANDLE, image, &mr, NULL, NULL, YES);
    vkDestroyImage(RDNA4R.dev, image, NULL);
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

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)desc {
    rdna4_radv_open();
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

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)err {
    rdna4_radv_open();
    return (id<MTLRenderPipelineState>)[[RDNA4RenderPipelineState alloc] initWithDevice:self descriptor:d noFallback:NO error:err];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)err {
    const uint64_t computeDeadline = rdna4_is_ws() ? (rdna4_now() + UINT64_C(2000000000)) : UINT64_MAX;
    NSData *spv = nil;
    NSDictionary *meta = nil;
    (void)rdna4x_translate_fn_with_samples_out(fn, "kernel", computeDeadline, &spv, &meta, err);
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = fn;
    return [self newComputePipelineStateWithDescriptor:d options:0 reflection:NULL error:err];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d
                                                             options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)refl
                                                               error:(NSError **)err {
    (void)options; (void)refl;
    rdna4_radv_open();
    return rdna4_compute_pso_cache_get(self, d, err);
}

@end
