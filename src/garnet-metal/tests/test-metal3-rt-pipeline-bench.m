// A/B benchmark and parity harness comparing VK_KHR_ray_query (GARNET_RT_PIPELINE=0)
// against VK_KHR_ray_tracing_pipeline / multi-IFT SBT (GARNET_RT_PIPELINE=1):
//   (a) 131,072-triangle displaced grid single-bounce (1280x720)
//   (b) 1280x720 multi-bounce path tracing (3 bounces + shadow ray per bounce)
//   (c) 640x360 multi-IFT scene (opaque triangle + 2 procedural AABB spheres + any-hit cutout)
//
// Build on macOS:
//   bash src/garnet-metal/tests/run-metal-test.sh --build-only metal3-rt-pipeline-bench <out>
// Run A/B comparison:
//   RDNA4M_ALLOW=1 GARNET_ALLOW=1 <out>/test-metal3-rt-pipeline-bench /path/to/GarnetMetal.bundle
// Single mode:
//   GARNET_RT_PIPELINE=1 RDNA4M_ALLOW=1 <out>/test-metal3-rt-pipeline-bench /path/to/GarnetMetal.bundle --mode 1
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <math.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

@interface NSObject (GarnetRTBenchAccelInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

static void failf(const char *msg) __attribute__((noreturn));
static void failf(const char *msg) {
    fprintf(stderr, "RT_PIPELINE_BENCH_FAIL %s\n", msg);
    _exit(1);
}

static void require(BOOL cond, const char *msg) {
    if (!cond) failf(msg);
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

static id<MTLDevice> createGarnetDevice(Class cls) {
    if (geteuid() == 0 && (getenv("GARNET_ALLOW") || getenv("RDNA4M_ALLOW")))
        setenv("GARNET_TEST_INPROC", "1", 0);
    id<MTLDevice> dev = nil;
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (iokit) {
        typedef void *(*io_matching_fn)(const char *);
        typedef uint32_t (*io_get_svc_fn)(uint32_t, void *);
        typedef int (*io_rel_fn)(uint32_t);
        io_matching_fn matchFn = (io_matching_fn)dlsym(iokit, "IOServiceMatching");
        io_get_svc_fn getSvcFn = (io_get_svc_fn)dlsym(iokit, "IOServiceGetMatchingService");
        io_rel_fn relFn = (io_rel_fn)dlsym(iokit, "IOObjectRelease");
        if (matchFn && getSvcFn) {
            void *matching = matchFn("GarnetAccelerator");
            uint32_t port = matching ? getSvcFn(0u, matching) : 0u;
            if (port) {
                if ([cls instancesRespondToSelector:@selector(initWithAcceleratorPort:)])
                    dev = [[cls alloc] initWithAcceleratorPort:port];
                if (relFn) relFn(port);
            }
        }
    }
    if (!dev) {
        dev = [[cls alloc] init];
        if (dev && [dev respondsToSelector:sel_registerName("initLimits")])
            ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
    }
    return dev;
}

static void finishOK(id<MTLCommandBuffer> cb, const char *tag) {
    require(cb != nil, tag);
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
        fprintf(stderr, "RT_PIPELINE_BENCH_FAIL %s: status=%lu err=%s\n",
                tag, (unsigned long)cb.status, cb.error ? cb.error.description.UTF8String : "nil");
        _exit(1);
    }
}

static MTLPackedFloat4x3 makeTransform(float tx, float ty, float tz, float sx, float sy, float sz) {
    MTLPackedFloat4x3 m;
    m.columns[0] = MTLPackedFloat3Make(sx, 0.0f, 0.0f);
    m.columns[1] = MTLPackedFloat3Make(0.0f, sy, 0.0f);
    m.columns[2] = MTLPackedFloat3Make(0.0f, 0.0f, sz);
    m.columns[3] = MTLPackedFloat3Make(tx, ty, tz);
    return m;
}

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t param0;
    uint32_t param1;
} BenchParams;

typedef struct {
    char name[32];
    uint32_t width;
    uint32_t height;
    uint32_t hitCount;
    uint32_t extraHits0; // scene C: procedural AABB hits
    uint32_t extraHits1; // scene C: any-hit triangle hits
    double compileMs;
    double meanMs;
    double gpuMs;
    double fps;
} SceneRecord;

#define BENCH_FILE_MAGIC 0x52544231u

typedef struct {
    uint32_t magic;
    uint32_t mode;
    uint32_t sceneCount;
    uint32_t reserved;
} BenchFileHeader;

static NSString *const kBenchShaders = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "using namespace metal::raytracing;\n"
    "\n"
    "struct BenchParams {\n"
    "    uint width;\n"
    "    uint height;\n"
    "    uint param0;\n"
    "    uint param1;\n"
    "};\n"
    "\n"
    "// Scene A: 100k+ triangle single-bounce primary visibility.\n"
    "kernel void trace_single_tri(\n"
    "    constant BenchParams &p [[buffer(0)]],\n"
    "    device float4 *out      [[buffer(1)]],\n"
    "    instance_acceleration_structure scene [[buffer(2)]],\n"
    "    uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= p.width || gid.y >= p.height) return;\n"
    "    float u = ((float)gid.x + 0.5f) / (float)p.width * 2.0f - 1.0f;\n"
    "    float v = 1.0f - ((float)gid.y + 0.5f) / (float)p.height * 2.0f;\n"
    "    float aspect = (float)p.width / (float)p.height;\n"
    "    ray r;\n"
    "    r.origin = float3(0.0f, 0.0f, 1.5f);\n"
    "    r.direction = normalize(float3(u * aspect * 0.65f, v * 0.65f, -1.0f));\n"
    "    r.min_distance = 0.001f;\n"
    "    r.max_distance = 100.0f;\n"
    "    intersector<triangle_data, instancing> it;\n"
    "    auto res = it.intersect(r, scene, 0xFF);\n"
    "    uint idx = gid.y * p.width + gid.x;\n"
    "    if (res.type == intersection_type::triangle) {\n"
    "        out[idx] = float4(1.0f, res.distance, res.triangle_barycentric_coord.x, res.triangle_barycentric_coord.y);\n"
    "    } else {\n"
    "        out[idx] = float4(0.0f, -1.0f, 0.0f, 0.0f);\n"
    "    }\n"
    "}\n"
    "\n"
    "static inline uint pcg_next(thread uint &state) {\n"
    "    state = state * 747796405u + 2891336453u;\n"
    "    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;\n"
    "    return (word >> 22u) ^ word;\n"
    "}\n"
    "static inline float pcg_f(thread uint &state) {\n"
    "    return (float)(pcg_next(state) >> 8u) * (1.0f / 16777216.0f);\n"
    "}\n"
    "static inline float3 hemi_dir(float3 n, float u1, float u2) {\n"
    "    float r = sqrt(max(0.0f, u1));\n"
    "    float phi = 6.2831853f * u2;\n"
    "    float x = r * cos(phi);\n"
    "    float y = r * sin(phi);\n"
    "    float z = sqrt(max(0.0f, 1.0f - u1));\n"
    "    float3 up = fabs(n.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);\n"
    "    float3 t = normalize(cross(up, n));\n"
    "    float3 b = cross(n, t);\n"
    "    return normalize(t * x + b * y + n * z);\n"
    "}\n"
    "static inline float3 surface_albedo(uint instId) {\n"
    "    if (instId == 1u) return float3(0.82f, 0.18f, 0.16f);\n"
    "    if (instId == 2u) return float3(0.18f, 0.78f, 0.22f);\n"
    "    if (instId == 4u) return float3(0.85f, 0.72f, 0.25f);\n"
    "    if (instId == 5u) return float3(0.25f, 0.55f, 0.88f);\n"
    "    return float3(0.75f, 0.75f, 0.75f);\n"
    "}\n"
    "static inline float3 approx_normal(uint instId, float3 d) {\n"
    "    float3 n = float3(0.0f, 1.0f, 0.0f);\n"
    "    if (instId == 1u) n = float3(1.0f, 0.0f, 0.0f);\n"
    "    else if (instId == 2u) n = float3(-1.0f, 0.0f, 0.0f);\n"
    "    else if (instId == 3u) n = float3(0.0f, 0.0f, 1.0f);\n"
    "    else if (instId == 4u) n = normalize(float3(0.35f, 0.85f, 0.35f));\n"
    "    else if (instId == 5u) n = normalize(float3(-0.4f, 0.75f, 0.5f));\n"
    "    return dot(n, d) < 0.0f ? n : -n;\n"
    "}\n"
    "\n"
    "// Scene B: 1280x720 3-bounce path tracing with sequential shadow rays.\n"
    "kernel void trace_pathtrace(\n"
    "    constant BenchParams &p [[buffer(0)]],\n"
    "    device float4 *out      [[buffer(1)]],\n"
    "    instance_acceleration_structure scene [[buffer(2)]],\n"
    "    uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= p.width || gid.y >= p.height) return;\n"
    "    uint idx = gid.y * p.width + gid.x;\n"
    "    uint rng = idx * 1973u + 9277u + p.param0 * 26699u;\n"
    "    float u = ((float)gid.x + 0.5f) / (float)p.width * 2.0f - 1.0f;\n"
    "    float v = 1.0f - ((float)gid.y + 0.5f) / (float)p.height * 2.0f;\n"
    "    float aspect = (float)p.width / (float)p.height;\n"
    "    float3 origin = float3(0.0f, 0.0f, 2.8f);\n"
    "    float3 dir = normalize(float3(u * aspect * 0.58f, v * 0.58f, -1.0f));\n"
    "    float3 throughput = float3(1.0f);\n"
    "    float3 radiance = float3(0.0f);\n"
    "    float primaryHit = 0.0f;\n"
    "    float3 lightPos = float3(0.0f, 1.65f, -1.5f);\n"
    "    intersector<triangle_data, instancing> it;\n"
    "    for (uint bounce = 0u; bounce < 3u; ++bounce) {\n"
    "        ray r;\n"
    "        r.origin = origin;\n"
    "        r.direction = dir;\n"
    "        r.min_distance = 0.002f;\n"
    "        r.max_distance = 50.0f;\n"
    "        auto hit = it.intersect(r, scene, 0xFF);\n"
    "        if (hit.type != intersection_type::triangle) {\n"
    "            float sky = 0.5f + 0.5f * dir.y;\n"
    "            radiance += throughput * mix(float3(0.08f, 0.10f, 0.14f), float3(0.22f, 0.28f, 0.40f), sky);\n"
    "            break;\n"
    "        }\n"
    "        if (bounce == 0u) primaryHit = 1.0f;\n"
    "        float3 pos = origin + dir * hit.distance;\n"
    "        float3 n = approx_normal(hit.instance_id, dir);\n"
    "        float3 alb = surface_albedo(hit.instance_id);\n"
    "        float3 toLight = lightPos - pos;\n"
    "        float lightDist = length(toLight);\n"
    "        float3 ldir = toLight / max(lightDist, 1e-4f);\n"
    "        float ndotl = max(0.0f, dot(n, ldir));\n"
    "        if (ndotl > 0.0f) {\n"
    "            ray sr;\n"
    "            sr.origin = pos + n * 0.004f;\n"
    "            sr.direction = ldir;\n"
    "            sr.min_distance = 0.002f;\n"
    "            sr.max_distance = max(0.003f, lightDist - 0.02f);\n"
    "            auto sh = it.intersect(sr, scene, 0xFF);\n"
    "            if (sh.type == intersection_type::none) {\n"
    "                float atten = 4.0f / (1.0f + 0.25f * lightDist * lightDist);\n"
    "                radiance += throughput * alb * (ndotl * atten);\n"
    "            }\n"
    "        }\n"
    "        throughput *= alb;\n"
    "        origin = pos + n * 0.004f;\n"
    "        dir = hemi_dir(n, pcg_f(rng), pcg_f(rng));\n"
    "    }\n"
    "    out[idx] = float4(radiance, primaryHit);\n"
    "}\n"
    "\n"
    "// Scene C: Multi-IFT (opaque tri + 2 procedural AABB spheres + any-hit cutout).\n"
    "struct SphereHit {\n"
    "    bool accept [[accept_intersection]];\n"
    "    float distance [[distance]];\n"
    "};\n"
    "[[intersection(bounding_box, instancing)]]\n"
    "SphereHit aabb_sphere_small(float3 origin [[origin]],\n"
    "                            float3 dir [[direction]],\n"
    "                            float tmin [[min_distance]],\n"
    "                            float tmax [[max_distance]])\n"
    "{\n"
    "    float a = dot(dir, dir);\n"
    "    float b = 2.0f * dot(origin, dir);\n"
    "    float c = dot(origin, origin) - 0.3025f; // r = 0.55\n"
    "    float disc = b * b - 4.0f * a * c;\n"
    "    SphereHit h = { false, 0.0f };\n"
    "    if (disc < 0.0f) return h;\n"
    "    float t = (-b - sqrt(disc)) / (2.0f * a);\n"
    "    if (t >= tmin && t <= tmax) { h.accept = true; h.distance = t; }\n"
    "    return h;\n"
    "}\n"
    "[[intersection(bounding_box, instancing)]]\n"
    "SphereHit aabb_sphere_large(float3 origin [[origin]],\n"
    "                            float3 dir [[direction]],\n"
    "                            float tmin [[min_distance]],\n"
    "                            float tmax [[max_distance]])\n"
    "{\n"
    "    float a = dot(dir, dir);\n"
    "    float b = 2.0f * dot(origin, dir);\n"
    "    float c = dot(origin, origin) - 0.49f; // r = 0.70\n"
    "    float disc = b * b - 4.0f * a * c;\n"
    "    SphereHit h = { false, 0.0f };\n"
    "    if (disc < 0.0f) return h;\n"
    "    float t = (-b - sqrt(disc)) / (2.0f * a);\n"
    "    if (t >= tmin && t <= tmax) { h.accept = true; h.distance = t; }\n"
    "    return h;\n"
    "}\n"
    "[[intersection(triangle, triangle_data, instancing)]]\n"
    "bool tri_anyhit_cutout(float2 bary [[barycentric_coord]]) {\n"
    "    return bary.x >= 0.25f && bary.y >= 0.25f;\n"
    "}\n"
    "kernel void trace_multi_ift(\n"
    "    constant BenchParams &p [[buffer(0)]],\n"
    "    device float4 *out      [[buffer(1)]],\n"
    "    instance_acceleration_structure scene [[buffer(2)]],\n"
    "    intersection_function_table<triangle_data, instancing> ift [[buffer(3)]],\n"
    "    uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= p.width || gid.y >= p.height) return;\n"
    "    float u = ((float)gid.x + 0.5f) / (float)p.width * 2.0f - 1.0f;\n"
    "    float v = 1.0f - ((float)gid.y + 0.5f) / (float)p.height * 2.0f;\n"
    "    float aspect = (float)p.width / (float)p.height;\n"
    "    ray r;\n"
    "    r.origin = float3(0.0f, 0.0f, 0.5f);\n"
    "    r.direction = normalize(float3(u * aspect * 0.65f, v * 0.65f, -1.0f));\n"
    "    r.min_distance = 0.001f;\n"
    "    r.max_distance = 100.0f;\n"
    "    intersector<triangle_data, instancing> it;\n"
    "    auto res = it.intersect(r, scene, 0xFF, ift);\n"
    "    uint idx = gid.y * p.width + gid.x;\n"
    "    if (res.type == intersection_type::triangle) {\n"
    "        out[idx] = float4(1.0f, res.distance, (float)res.instance_id, res.triangle_barycentric_coord.x);\n"
    "    } else if (res.type == intersection_type::bounding_box) {\n"
    "        out[idx] = float4(2.0f, res.distance, (float)res.instance_id, 0.0f);\n"
    "    } else {\n"
    "        out[idx] = float4(0.0f, -1.0f, -1.0f, 0.0f);\n"
    "    }\n"
    "}\n";

static id<MTLAccelerationStructure> buildTriBLAS(
    id<MTLDevice> dev, id<MTLCommandQueue> q,
    const float *verts, NSUInteger vertCount,
    const uint32_t *indices, NSUInteger triCount,
    BOOL opaque, const char *tag)
{
    id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts length:vertCount * sizeof(float) * 3
                                         options:MTLResourceStorageModeShared];
    require(vbuf != nil, "vertex buffer alloc");
    id<MTLBuffer> ibuf = indices ? [dev newBufferWithBytes:indices length:triCount * sizeof(uint32_t) * 3
                                                   options:MTLResourceStorageModeShared] : nil;
    if (indices) require(ibuf != nil, "index buffer alloc");

    MTLAccelerationStructureTriangleGeometryDescriptor *g =
        [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    g.vertexBuffer = vbuf;
    g.vertexBufferOffset = 0;
    g.vertexStride = sizeof(float) * 3;
    if (ibuf) {
        g.indexBuffer = ibuf;
        g.indexBufferOffset = 0;
        g.indexType = MTLIndexTypeUInt32;
    }
    g.triangleCount = triCount;
    g.opaque = opaque;

    MTLPrimitiveAccelerationStructureDescriptor *d = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    d.geometryDescriptors = @[ g ];
    MTLAccelerationStructureSizes sz = [dev accelerationStructureSizesWithDescriptor:d];
    require(sz.accelerationStructureSize > 0 && sz.buildScratchBufferSize > 0, tag);
    id<MTLAccelerationStructure> as = [dev newAccelerationStructureWithSize:sz.accelerationStructureSize];
    id<MTLBuffer> scratch = [dev newBufferWithLength:sz.buildScratchBufferSize options:MTLResourceStorageModePrivate];
    require(as != nil && scratch != nil, tag);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
    [enc buildAccelerationStructure:as descriptor:d scratchBuffer:scratch scratchBufferOffset:0];
    [enc endEncoding];
    finishOK(cb, tag);
    return as;
}

static id<MTLAccelerationStructure> buildAabbBLAS(
    id<MTLDevice> dev, id<MTLCommandQueue> q, float halfExtent, const char *tag)
{
    float aabb[6] = { -halfExtent, -halfExtent, -halfExtent, halfExtent, halfExtent, halfExtent };
    id<MTLBuffer> bbuf = [dev newBufferWithBytes:aabb length:sizeof(aabb) options:MTLResourceStorageModeShared];
    require(bbuf != nil, "aabb buffer alloc");

    MTLAccelerationStructureBoundingBoxGeometryDescriptor *g =
        [MTLAccelerationStructureBoundingBoxGeometryDescriptor descriptor];
    g.boundingBoxBuffer = bbuf;
    g.boundingBoxBufferOffset = 0;
    g.boundingBoxStride = sizeof(aabb);
    g.boundingBoxCount = 1;
    g.opaque = NO;

    MTLPrimitiveAccelerationStructureDescriptor *d = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    d.geometryDescriptors = @[ g ];
    MTLAccelerationStructureSizes sz = [dev accelerationStructureSizesWithDescriptor:d];
    require(sz.accelerationStructureSize > 0 && sz.buildScratchBufferSize > 0, tag);
    id<MTLAccelerationStructure> as = [dev newAccelerationStructureWithSize:sz.accelerationStructureSize];
    id<MTLBuffer> scratch = [dev newBufferWithLength:sz.buildScratchBufferSize options:MTLResourceStorageModePrivate];
    require(as != nil && scratch != nil, tag);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
    [enc buildAccelerationStructure:as descriptor:d scratchBuffer:scratch scratchBufferOffset:0];
    [enc endEncoding];
    finishOK(cb, tag);
    return as;
}

static id<MTLAccelerationStructure> buildTLAS(
    id<MTLDevice> dev, id<MTLCommandQueue> q,
    NSArray<id<MTLAccelerationStructure>> *blasList,
    const MTLAccelerationStructureInstanceDescriptor *insts,
    NSUInteger count, const char *tag)
{
    id<MTLBuffer> ibuf = [dev newBufferWithBytes:insts
                                          length:count * sizeof(MTLAccelerationStructureInstanceDescriptor)
                                         options:MTLResourceStorageModeShared];
    require(ibuf != nil, "instance buffer alloc");

    MTLInstanceAccelerationStructureDescriptor *d = [MTLInstanceAccelerationStructureDescriptor descriptor];
    d.instancedAccelerationStructures = blasList;
    d.instanceCount = count;
    d.instanceDescriptorBuffer = ibuf;
    d.instanceDescriptorStride = sizeof(MTLAccelerationStructureInstanceDescriptor);
    d.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeDefault;

    MTLAccelerationStructureSizes sz = [dev accelerationStructureSizesWithDescriptor:d];
    require(sz.accelerationStructureSize > 0 && sz.buildScratchBufferSize > 0, tag);
    id<MTLAccelerationStructure> as = [dev newAccelerationStructureWithSize:sz.accelerationStructureSize];
    id<MTLBuffer> scratch = [dev newBufferWithLength:sz.buildScratchBufferSize options:MTLResourceStorageModePrivate];
    require(as != nil && scratch != nil, tag);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
    [enc buildAccelerationStructure:as descriptor:d scratchBuffer:scratch scratchBufferOffset:0];
    [enc endEncoding];
    finishOK(cb, tag);
    return as;
}

static void timeDispatch(
    id<MTLCommandQueue> q,
    id<MTLComputePipelineState> pso,
    id<MTLBuffer> paramBuf,
    id<MTLBuffer> outBuf,
    id<MTLAccelerationStructure> tlas,
    NSArray<id<MTLAccelerationStructure>> *blases,
    id<MTLIntersectionFunctionTable> ift,
    uint32_t width, uint32_t height,
    uint32_t iters,
    double *meanMsOut, double *gpuMsOut)
{
    const MTLSize grid = MTLSizeMake(width, height, 1);
    const MTLSize tpg = MTLSizeMake(8, 8, 1);

    // Warmup dispatch (triggers any first-dispatch SBT / pipeline caches).
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        for (id<MTLAccelerationStructure> b in blases) [ce useResource:b usage:MTLResourceUsageRead];
        [ce setBuffer:paramBuf offset:0 atIndex:0];
        [ce setBuffer:outBuf offset:0 atIndex:1];
        [ce setAccelerationStructure:tlas atBufferIndex:2];
        if (ift) [ce setIntersectionFunctionTable:ift atBufferIndex:3];
        [ce dispatchThreads:grid threadsPerThreadgroup:tpg];
        [ce endEncoding];
        finishOK(cb, "bench-warmup");
    }

    double hostSum = 0.0, gpuSum = 0.0;
    uint32_t gpuSamples = 0;
    for (uint32_t i = 0; i < iters; ++i) {
        double t0 = now_ms();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        for (id<MTLAccelerationStructure> b in blases) [ce useResource:b usage:MTLResourceUsageRead];
        [ce setBuffer:paramBuf offset:0 atIndex:0];
        [ce setBuffer:outBuf offset:0 atIndex:1];
        [ce setAccelerationStructure:tlas atBufferIndex:2];
        if (ift) [ce setIntersectionFunctionTable:ift atBufferIndex:3];
        [ce dispatchThreads:grid threadsPerThreadgroup:tpg];
        [ce endEncoding];
        finishOK(cb, "bench-iter");
        double t1 = now_ms();
        hostSum += (t1 - t0);
        if (cb.GPUStartTime > 0.0 && cb.GPUEndTime >= cb.GPUStartTime) {
            gpuSum += (cb.GPUEndTime - cb.GPUStartTime) * 1e3;
            gpuSamples++;
        }
    }
    *meanMsOut = hostSum / (double)iters;
    *gpuMsOut = gpuSamples ? (gpuSum / (double)gpuSamples) : 0.0;
}

static NSData *runSceneA(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                         uint32_t iters, SceneRecord *recOut)
{
    // 256x256 grid = 131,072 triangles.
    const uint32_t N = 256u;
    const uint32_t vCount = (N + 1u) * (N + 1u);
    const uint32_t tCount = N * N * 2u;
    float *verts = (float *)malloc((size_t)vCount * 3u * sizeof(float));
    uint32_t *idx = (uint32_t *)malloc((size_t)tCount * 3u * sizeof(uint32_t));
    require(verts != NULL && idx != NULL, "scene A mesh alloc");
    for (uint32_t y = 0; y <= N; ++y) {
        float fy = ((float)y / (float)N) * 6.4f - 3.2f;
        for (uint32_t x = 0; x <= N; ++x) {
            float fx = ((float)x / (float)N) * 11.0f - 5.5f;
            float fz = -3.0f + 0.35f * sinf(fx * 3.0f) * cosf(fy * 3.0f);
            size_t o = ((size_t)y * (N + 1u) + x) * 3u;
            verts[o + 0] = fx;
            verts[o + 1] = fy;
            verts[o + 2] = fz;
        }
    }
    size_t ti = 0;
    for (uint32_t y = 0; y < N; ++y) {
        for (uint32_t x = 0; x < N; ++x) {
            uint32_t v00 = y * (N + 1u) + x;
            uint32_t v10 = v00 + 1u;
            uint32_t v01 = v00 + (N + 1u);
            uint32_t v11 = v01 + 1u;
            idx[ti++] = v00; idx[ti++] = v10; idx[ti++] = v11;
            idx[ti++] = v00; idx[ti++] = v11; idx[ti++] = v01;
        }
    }
    id<MTLAccelerationStructure> blas = buildTriBLAS(dev, q, verts, vCount, idx, tCount, YES, "sceneA-blas");
    free(verts);
    free(idx);

    MTLAccelerationStructureInstanceDescriptor inst;
    memset(&inst, 0, sizeof(inst));
    inst.transformationMatrix = makeTransform(0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f);
    inst.options = MTLAccelerationStructureInstanceOptionOpaque;
    inst.mask = 0xFFu;
    inst.intersectionFunctionTableOffset = 0u;
    inst.accelerationStructureIndex = 0u;
    id<MTLAccelerationStructure> tlas = buildTLAS(dev, q, @[ blas ], &inst, 1, "sceneA-tlas");

    id<MTLFunction> fn = [lib newFunctionWithName:@"trace_single_tri"];
    require(fn != nil, "trace_single_tri missing");
    NSError *err = nil;
    double c0 = now_ms();
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    double compileMs = now_ms() - c0;
    require(pso != nil && !err, "sceneA PSO failed");

    const uint32_t W = 1280u, H = 720u;
    BenchParams bp = { W, H, 0u, 0u };
    id<MTLBuffer> pbuf = [dev newBufferWithBytes:&bp length:sizeof(bp) options:MTLResourceStorageModeShared];
    const size_t outBytes = (size_t)W * H * sizeof(float) * 4u;
    id<MTLBuffer> obuf = [dev newBufferWithLength:outBytes options:MTLResourceStorageModeShared];
    require(pbuf != nil && obuf != nil, "sceneA buffers");
    memset(obuf.contents, 0, outBytes);

    double meanMs = 0.0, gpuMs = 0.0;
    timeDispatch(q, pso, pbuf, obuf, tlas, @[ blas ], nil, W, H, iters, &meanMs, &gpuMs);

    const float *px = (const float *)obuf.contents;
    uint32_t hits = 0;
    for (size_t i = 0; i < (size_t)W * H; ++i) {
        require(isfinite(px[i * 4 + 0]) && isfinite(px[i * 4 + 1]), "sceneA non-finite output");
        if (px[i * 4 + 0] > 0.5f) hits++;
    }
    require(hits > (W * H) / 2u, "sceneA expected >50% primary hits on 131k-tri mesh");

    memset(recOut, 0, sizeof(*recOut));
    snprintf(recOut->name, sizeof(recOut->name), "A_131k_tri_single");
    recOut->width = W;
    recOut->height = H;
    recOut->hitCount = hits;
    recOut->compileMs = compileMs;
    recOut->meanMs = meanMs;
    recOut->gpuMs = gpuMs;
    recOut->fps = meanMs > 0.0 ? 1000.0 / meanMs : 0.0;
    return [NSData dataWithBytes:obuf.contents length:outBytes];
}

static id<MTLAccelerationStructure> buildUnitQuadBLAS(id<MTLDevice> dev, id<MTLCommandQueue> q,
                                                      BOOL opaque, const char *tag)
{
    static const float verts[12] = {
        -1.0f, -1.0f, 0.0f,   1.0f, -1.0f, 0.0f,
         1.0f,  1.0f, 0.0f,  -1.0f,  1.0f, 0.0f
    };
    static const uint32_t idx[6] = { 0, 1, 2, 0, 2, 3 };
    return buildTriBLAS(dev, q, verts, 4, idx, 2, opaque, tag);
}

static id<MTLAccelerationStructure> buildUnitCubeBLAS(id<MTLDevice> dev, id<MTLCommandQueue> q, const char *tag) {
    static const float verts[24] = {
        -0.5f, -0.5f, -0.5f,  0.5f, -0.5f, -0.5f,  0.5f,  0.5f, -0.5f, -0.5f,  0.5f, -0.5f,
        -0.5f, -0.5f,  0.5f,  0.5f, -0.5f,  0.5f,  0.5f,  0.5f,  0.5f, -0.5f,  0.5f,  0.5f,
    };
    static const uint32_t idx[36] = {
        0, 2, 1, 0, 3, 2,  4, 5, 6, 4, 6, 7,
        0, 1, 5, 0, 5, 4,  2, 3, 7, 2, 7, 6,
        0, 4, 7, 0, 7, 3,  1, 2, 6, 1, 6, 5,
    };
    return buildTriBLAS(dev, q, verts, 8, idx, 12, YES, tag);
}

static NSData *runSceneB(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                         uint32_t iters, SceneRecord *recOut)
{
    id<MTLAccelerationStructure> quadBLAS = buildUnitQuadBLAS(dev, q, YES, "sceneB-quad");
    id<MTLAccelerationStructure> cubeBLAS = buildUnitCubeBLAS(dev, q, "sceneB-cube");
    NSArray<id<MTLAccelerationStructure>> *blases = @[ quadBLAS, cubeBLAS ];

    // Cornell-style enclosure: floor, left wall, right wall, back wall, and 2 boxes.
    MTLAccelerationStructureInstanceDescriptor insts[6];
    memset(insts, 0, sizeof(insts));
    // 0: Floor (y = -1.8)
    insts[0].transformationMatrix.columns[0] = MTLPackedFloat3Make(2.5f, 0.0f, 0.0f);
    insts[0].transformationMatrix.columns[1] = MTLPackedFloat3Make(0.0f, 0.0f, -2.5f);
    insts[0].transformationMatrix.columns[2] = MTLPackedFloat3Make(0.0f, 1.0f, 0.0f);
    insts[0].transformationMatrix.columns[3] = MTLPackedFloat3Make(0.0f, -1.8f, -1.5f);
    insts[0].accelerationStructureIndex = 0u;
    // 1: Left wall (x = -2.2)
    insts[1].transformationMatrix.columns[0] = MTLPackedFloat3Make(0.0f, 0.0f, 2.5f);
    insts[1].transformationMatrix.columns[1] = MTLPackedFloat3Make(0.0f, 2.0f, 0.0f);
    insts[1].transformationMatrix.columns[2] = MTLPackedFloat3Make(1.0f, 0.0f, 0.0f);
    insts[1].transformationMatrix.columns[3] = MTLPackedFloat3Make(-2.2f, 0.0f, -1.5f);
    insts[1].accelerationStructureIndex = 0u;
    // 2: Right wall (x = +2.2)
    insts[2].transformationMatrix.columns[0] = MTLPackedFloat3Make(0.0f, 0.0f, -2.5f);
    insts[2].transformationMatrix.columns[1] = MTLPackedFloat3Make(0.0f, 2.0f, 0.0f);
    insts[2].transformationMatrix.columns[2] = MTLPackedFloat3Make(-1.0f, 0.0f, 0.0f);
    insts[2].transformationMatrix.columns[3] = MTLPackedFloat3Make(2.2f, 0.0f, -1.5f);
    insts[2].accelerationStructureIndex = 0u;
    // 3: Back wall (z = -3.8)
    insts[3].transformationMatrix = makeTransform(0.0f, 0.0f, -3.8f, 2.5f, 2.0f, 1.0f);
    insts[3].accelerationStructureIndex = 0u;
    // 4: Tall box left
    insts[4].transformationMatrix = makeTransform(-0.85f, -0.75f, -2.1f, 1.0f, 2.1f, 1.0f);
    insts[4].accelerationStructureIndex = 1u;
    // 5: Short box right
    insts[5].transformationMatrix = makeTransform(0.9f, -1.15f, -1.5f, 1.15f, 1.3f, 1.15f);
    insts[5].accelerationStructureIndex = 1u;
    for (int i = 0; i < 6; ++i) {
        insts[i].options = MTLAccelerationStructureInstanceOptionOpaque;
        insts[i].mask = 0xFFu;
        insts[i].intersectionFunctionTableOffset = 0u;
    }
    id<MTLAccelerationStructure> tlas = buildTLAS(dev, q, blases, insts, 6, "sceneB-tlas");

    id<MTLFunction> fn = [lib newFunctionWithName:@"trace_pathtrace"];
    require(fn != nil, "trace_pathtrace missing");
    NSError *err = nil;
    double c0 = now_ms();
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    double compileMs = now_ms() - c0;
    require(pso != nil && !err, "sceneB PSO failed");

    const uint32_t W = 1280u, H = 720u;
    BenchParams bp = { W, H, 1u, 0u };
    id<MTLBuffer> pbuf = [dev newBufferWithBytes:&bp length:sizeof(bp) options:MTLResourceStorageModeShared];
    const size_t outBytes = (size_t)W * H * sizeof(float) * 4u;
    id<MTLBuffer> obuf = [dev newBufferWithLength:outBytes options:MTLResourceStorageModeShared];
    require(pbuf != nil && obuf != nil, "sceneB buffers");
    memset(obuf.contents, 0, outBytes);

    double meanMs = 0.0, gpuMs = 0.0;
    timeDispatch(q, pso, pbuf, obuf, tlas, blases, nil, W, H, iters, &meanMs, &gpuMs);

    const float *px = (const float *)obuf.contents;
    uint32_t hits = 0;
    for (size_t i = 0; i < (size_t)W * H; ++i) {
        require(isfinite(px[i * 4 + 0]) && isfinite(px[i * 4 + 1]) &&
                isfinite(px[i * 4 + 2]) && isfinite(px[i * 4 + 3]), "sceneB non-finite output");
        if (px[i * 4 + 3] > 0.5f) hits++;
    }
    require(hits > (W * H) / 2u, "sceneB expected >50% primary room hits");

    memset(recOut, 0, sizeof(*recOut));
    snprintf(recOut->name, sizeof(recOut->name), "B_720p_pathtrace");
    recOut->width = W;
    recOut->height = H;
    recOut->hitCount = hits;
    recOut->compileMs = compileMs;
    recOut->meanMs = meanMs;
    recOut->gpuMs = gpuMs;
    recOut->fps = meanMs > 0.0 ? 1000.0 / meanMs : 0.0;
    return [NSData dataWithBytes:obuf.contents length:outBytes];
}

static NSData *runSceneC(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                         uint32_t iters, SceneRecord *recOut)
{
    id<MTLAccelerationStructure> opaqueQuad = buildUnitQuadBLAS(dev, q, YES, "sceneC-opaque-quad");
    id<MTLAccelerationStructure> aabbSmall = buildAabbBLAS(dev, q, 0.60f, "sceneC-aabb-small");
    id<MTLAccelerationStructure> aabbLarge = buildAabbBLAS(dev, q, 0.75f, "sceneC-aabb-large");
    id<MTLAccelerationStructure> nonOpaqueTri = buildUnitQuadBLAS(dev, q, NO, "sceneC-anyhit-quad");
    NSArray<id<MTLAccelerationStructure>> *blases = @[ opaqueQuad, aabbSmall, aabbLarge, nonOpaqueTri ];

    MTLAccelerationStructureInstanceDescriptor insts[4];
    memset(insts, 0, sizeof(insts));
    // Instance 0 -> IFT slot 0 (opaque triangle backdrop)
    insts[0].transformationMatrix = makeTransform(0.0f, 0.0f, -5.0f, 3.8f, 2.4f, 1.0f);
    insts[0].options = MTLAccelerationStructureInstanceOptionOpaque;
    insts[0].mask = 0xFFu;
    insts[0].intersectionFunctionTableOffset = 0u;
    insts[0].accelerationStructureIndex = 0u;
    // Instance 1 -> IFT slot 1 (procedural small sphere, left)
    insts[1].transformationMatrix = makeTransform(-0.95f, 0.05f, -2.9f, 1.0f, 1.0f, 1.0f);
    insts[1].options = MTLAccelerationStructureInstanceOptionNonOpaque;
    insts[1].mask = 0xFFu;
    insts[1].intersectionFunctionTableOffset = 1u;
    insts[1].accelerationStructureIndex = 1u;
    // Instance 2 -> IFT slot 2 (procedural large sphere, right)
    insts[2].transformationMatrix = makeTransform(0.85f, -0.05f, -3.1f, 1.0f, 1.0f, 1.0f);
    insts[2].options = MTLAccelerationStructureInstanceOptionNonOpaque;
    insts[2].mask = 0xFFu;
    insts[2].intersectionFunctionTableOffset = 2u;
    insts[2].accelerationStructureIndex = 2u;
    // Instance 3 -> IFT slot 3 (any-hit triangle cutout, center foreground)
    insts[3].transformationMatrix = makeTransform(0.0f, 0.0f, -2.0f, 0.65f, 0.65f, 1.0f);
    insts[3].options = MTLAccelerationStructureInstanceOptionNonOpaque;
    insts[3].mask = 0xFFu;
    insts[3].intersectionFunctionTableOffset = 3u;
    insts[3].accelerationStructureIndex = 3u;

    id<MTLAccelerationStructure> tlas = buildTLAS(dev, q, blases, insts, 4, "sceneC-tlas");

    id<MTLFunction> fnTrace = [lib newFunctionWithName:@"trace_multi_ift"];
    id<MTLFunction> fnSmall = [lib newFunctionWithName:@"aabb_sphere_small"];
    id<MTLFunction> fnLarge = [lib newFunctionWithName:@"aabb_sphere_large"];
    id<MTLFunction> fnAnyHit = [lib newFunctionWithName:@"tri_anyhit_cutout"];
    require(fnTrace && fnSmall && fnLarge && fnAnyHit, "sceneC shaders missing");

    MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
    cpd.computeFunction = fnTrace;
    MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
    lf.functions = @[ fnSmall, fnLarge, fnAnyHit ];
    cpd.linkedFunctions = lf;

    NSError *err = nil;
    double c0 = now_ms();
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd
                                                                         options:MTLPipelineOptionNone
                                                                      reflection:nil
                                                                           error:&err];
    double compileMs = now_ms() - c0;
    require(pso != nil && !err, "sceneC multi-IFT PSO failed");

    id<MTLFunctionHandle> hSmall = [pso functionHandleWithFunction:fnSmall];
    id<MTLFunctionHandle> hLarge = [pso functionHandleWithFunction:fnLarge];
    id<MTLFunctionHandle> hAnyHit = [pso functionHandleWithFunction:fnAnyHit];
    require(hSmall && hLarge && hAnyHit, "sceneC IFT handles missing");

    MTLIntersectionFunctionTableDescriptor *iftd =
        [MTLIntersectionFunctionTableDescriptor intersectionFunctionTableDescriptor];
    iftd.functionCount = 4;
    id<MTLIntersectionFunctionTable> ift = [pso newIntersectionFunctionTableWithDescriptor:iftd];
    require(ift != nil, "sceneC IFT creation failed");
    const MTLIntersectionFunctionSignature sig =
        MTLIntersectionFunctionSignatureInstancing | MTLIntersectionFunctionSignatureTriangleData;
    [ift setOpaqueTriangleIntersectionFunctionWithSignature:sig atIndex:0];
    [ift setFunction:hSmall atIndex:1];
    [ift setFunction:hLarge atIndex:2];
    [ift setFunction:hAnyHit atIndex:3];

    const uint32_t W = 640u, H = 360u;
    BenchParams bp = { W, H, 0u, 0u };
    id<MTLBuffer> pbuf = [dev newBufferWithBytes:&bp length:sizeof(bp) options:MTLResourceStorageModeShared];
    const size_t outBytes = (size_t)W * H * sizeof(float) * 4u;
    id<MTLBuffer> obuf = [dev newBufferWithLength:outBytes options:MTLResourceStorageModeShared];
    require(pbuf != nil && obuf != nil, "sceneC buffers");
    memset(obuf.contents, 0, outBytes);

    double meanMs = 0.0, gpuMs = 0.0;
    timeDispatch(q, pso, pbuf, obuf, tlas, blases, ift, W, H, iters, &meanMs, &gpuMs);

    const float *px = (const float *)obuf.contents;
    uint32_t totalHits = 0, procSmallHits = 0, procLargeHits = 0, anyHitTriHits = 0, opaqueTriHits = 0;
    for (size_t i = 0; i < (size_t)W * H; ++i) {
        float ht = px[i * 4 + 0];
        float dist = px[i * 4 + 1];
        float instId = px[i * 4 + 2];
        require(isfinite(ht) && isfinite(dist) && isfinite(instId), "sceneC non-finite output");
        if (ht > 0.5f) {
            totalHits++;
            if (ht > 1.5f) {
                if ((int)(instId + 0.5f) == 1) procSmallHits++;
                else if ((int)(instId + 0.5f) == 2) procLargeHits++;
            } else {
                if ((int)(instId + 0.5f) == 3) anyHitTriHits++;
                else if ((int)(instId + 0.5f) == 0) opaqueTriHits++;
            }
        }
    }
    require(opaqueTriHits > 0 && procSmallHits > 0 && procLargeHits > 0 && anyHitTriHits > 0,
            "sceneC must observe hits across opaque, both procedural AABBs, and any-hit cutout");

    memset(recOut, 0, sizeof(*recOut));
    snprintf(recOut->name, sizeof(recOut->name), "C_multi_ift_aabb");
    recOut->width = W;
    recOut->height = H;
    recOut->hitCount = totalHits;
    recOut->extraHits0 = procSmallHits + procLargeHits;
    recOut->extraHits1 = anyHitTriHits;
    recOut->compileMs = compileMs;
    recOut->meanMs = meanMs;
    recOut->gpuMs = gpuMs;
    recOut->fps = meanMs > 0.0 ? 1000.0 / meanMs : 0.0;
    return [NSData dataWithBytes:obuf.contents length:outBytes];
}

static void writeOutputFile(const char *path, uint32_t mode,
                            const SceneRecord *recs, NSArray<NSData *> *payloads)
{
    FILE *fp = fopen(path, "wb");
    require(fp != NULL, "fopen output failed");
    BenchFileHeader hdr = { BENCH_FILE_MAGIC, mode, (uint32_t)payloads.count, 0u };
    require(fwrite(&hdr, sizeof(hdr), 1, fp) == 1, "write header failed");
    for (NSUInteger i = 0; i < payloads.count; ++i) {
        NSData *d = payloads[i];
        uint64_t len = (uint64_t)d.length;
        require(fwrite(&recs[i], sizeof(SceneRecord), 1, fp) == 1, "write record failed");
        require(fwrite(&len, sizeof(len), 1, fp) == 1, "write len failed");
        require(fwrite(d.bytes, 1, d.length, fp) == d.length, "write payload failed");
    }
    fclose(fp);
}

static int runSingleMode(const char *target, int mode, const char *sceneOpt,
                         uint32_t iters, const char *outPath)
{
    setenv("GARNET_RT_PIPELINE", mode ? "1" : "0", 1);
    id<MTLDevice> dev = nil;
    if (strcmp(target, "--reference") == 0 || strcmp(target, "--system") == 0) {
        dev = MTLCreateSystemDefaultDevice();
    } else {
        setenv("RDNA4M_ALLOW", "1", 1);
        NSError *err = nil;
        if (![[NSBundle bundleWithPath:@(target)] loadAndReturnError:&err])
            failf("GarnetMetal bundle load failed");
        Class cls = objc_getClass("GarnetDevice");
        require(cls != Nil, "GarnetDevice class missing");
        dev = createGarnetDevice(cls);
    }
    require(dev != nil, "MTLDevice unavailable");
    require(dev.supportsRaytracing, "device does not report supportsRaytracing");
    id<MTLCommandQueue> q = [dev newCommandQueue];
    require(q != nil, "command queue unavailable");

    NSError *err = nil;
    MTLCompileOptions *opts = [MTLCompileOptions new];
    opts.languageVersion = MTLLanguageVersion2_4;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kBenchShaders options:opts error:&err];
    if (!lib) {
        fprintf(stderr, "RT_PIPELINE_BENCH_FAIL shader compile: %s\n",
                err ? err.description.UTF8String : "nil");
        return 1;
    }

    SceneRecord recs[3];
    NSMutableArray<NSData *> *payloads = [NSMutableArray arrayWithCapacity:3];
    NSUInteger count = 0;
    BOOL doAll = strcmp(sceneOpt, "all") == 0;
    if (doAll || strcmp(sceneOpt, "a") == 0) {
        [payloads addObject:runSceneA(dev, q, lib, iters, &recs[count++])];
    }
    if (doAll || strcmp(sceneOpt, "b") == 0) {
        [payloads addObject:runSceneB(dev, q, lib, iters, &recs[count++])];
    }
    if (doAll || strcmp(sceneOpt, "c") == 0) {
        [payloads addObject:runSceneC(dev, q, lib, iters, &recs[count++])];
    }
    require(count > 0, "no scenes selected");

    for (NSUInteger i = 0; i < count; ++i) {
        printf("RT_BENCH mode=%d scene=%s size=%ux%u compile_ms=%.2f mean_ms=%.3f gpu_ms=%.3f fps=%.1f hits=%u",
               mode, recs[i].name, recs[i].width, recs[i].height,
               recs[i].compileMs, recs[i].meanMs, recs[i].gpuMs, recs[i].fps, recs[i].hitCount);
        if (recs[i].extraHits0 || recs[i].extraHits1)
            printf(" aabb_hits=%u anyhit_hits=%u", recs[i].extraHits0, recs[i].extraHits1);
        printf("\n");
    }
    if (outPath) writeOutputFile(outPath, (uint32_t)mode, recs, payloads);
    return 0;
}

static int spawnMode(const char *selfPath, const char *target, int mode,
                     const char *sceneOpt, uint32_t iters, const char *outPath)
{
    char modeStr[8], iterStr[16];
    snprintf(modeStr, sizeof(modeStr), "%d", mode);
    snprintf(iterStr, sizeof(iterStr), "%u", iters);
    const char *argv[] = {
        selfPath, target,
        "--mode", modeStr,
        "--scene", sceneOpt,
        "--iters", iterStr,
        "--out", outPath,
        NULL
    };
    pid_t pid = 0;
    int rc = posix_spawn(&pid, selfPath, NULL, NULL, (char *const *)argv, environ);
    if (rc != 0) {
        fprintf(stderr, "RT_PIPELINE_BENCH_FAIL posix_spawn(mode=%d) = %d\n", mode, rc);
        return 1;
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "RT_PIPELINE_BENCH_FAIL child mode=%d failed (status=0x%x)\n", mode, status);
        return 1;
    }
    return 0;
}

static int compareABFiles(const char *path0, const char *path1) {
    FILE *f0 = fopen(path0, "rb");
    FILE *f1 = fopen(path1, "rb");
    require(f0 != NULL && f1 != NULL, "open A/B temp files failed");
    BenchFileHeader h0, h1;
    require(fread(&h0, sizeof(h0), 1, f0) == 1 && fread(&h1, sizeof(h1), 1, f1) == 1, "read A/B headers");
    require(h0.magic == BENCH_FILE_MAGIC && h1.magic == BENCH_FILE_MAGIC &&
            h0.sceneCount == h1.sceneCount && h0.sceneCount > 0, "mismatched A/B headers");

    int failures = 0;
    printf("\n=== RT Pipeline A/B Summary (GARNET_RT_PIPELINE=0 vs 1) ===\n");
    printf("%-18s %8s %8s %9s %9s %8s %8s %7s %9s %10s %s\n",
           "Scene", "Cmp0(ms)", "Cmp1(ms)", "ms(RQ=0)", "ms(RT=1)", "FPS(0)", "FPS(1)", "Speedup", "Hits(0=1)", "MaxAbsDiff", "Status");
    for (uint32_t s = 0; s < h0.sceneCount; ++s) {
        SceneRecord r0, r1;
        uint64_t len0 = 0, len1 = 0;
        require(fread(&r0, sizeof(r0), 1, f0) == 1 && fread(&len0, sizeof(len0), 1, f0) == 1, "read r0");
        require(fread(&r1, sizeof(r1), 1, f1) == 1 && fread(&len1, sizeof(len1), 1, f1) == 1, "read r1");
        require(len0 == len1 && (len0 % sizeof(float)) == 0, "payload length mismatch");
        float *p0 = (float *)malloc((size_t)len0);
        float *p1 = (float *)malloc((size_t)len1);
        require(p0 != NULL && p1 != NULL, "compare buffer alloc");
        require(fread(p0, 1, (size_t)len0, f0) == (size_t)len0 &&
                fread(p1, 1, (size_t)len1, f1) == (size_t)len1, "read payloads");

        float maxDiff = 0.0f;
        uint64_t mismatchElems = 0;
        const size_t nFloats = (size_t)(len0 / sizeof(float));
        for (size_t i = 0; i < nFloats; ++i) {
            float d = fabsf(p0[i] - p1[i]);
            if (!isfinite(d)) { maxDiff = INFINITY; mismatchElems++; break; }
            if (d > maxDiff) maxDiff = d;
            if (d > 1e-4f) mismatchElems++;
        }
        free(p0);
        free(p1);

        BOOL hitMatch = (r0.hitCount == r1.hitCount) &&
                        (r0.extraHits0 == r1.extraHits0) &&
                        (r0.extraHits1 == r1.extraHits1);
        BOOL pass = hitMatch && (maxDiff <= 1e-4f) && (mismatchElems == 0);
        if (!pass) failures++;
        double speedup = r1.meanMs > 0.0 ? (r0.meanMs / r1.meanMs) : 0.0;
        printf("%-18s %8.2f %8.2f %9.3f %9.3f %8.1f %8.1f %6.2fx %9u %10.6f %s\n",
               r0.name, r0.compileMs, r1.compileMs, r0.meanMs, r1.meanMs, r0.fps, r1.fps, speedup,
               r1.hitCount, maxDiff, pass ? "PASS" : "FAIL");
        if (!pass) {
            fprintf(stderr, "MISMATCH %s: hits0=%u hits1=%u aabb0=%u aabb1=%u anyhit0=%u anyhit1=%u elems=%llu maxDiff=%.6f\n",
                    r0.name, r0.hitCount, r1.hitCount, r0.extraHits0, r1.extraHits0,
                    r0.extraHits1, r1.extraHits1, (unsigned long long)mismatchElems, maxDiff);
        }
    }
    fclose(f0);
    fclose(f1);
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        if (argc < 2) {
            fprintf(stderr, "Usage: %s BUNDLE|--system|--reference [--mode 0|1] [--scene a|b|c|all] [--iters N] [--out FILE]\n", argv[0]);
            return 2;
        }
        const char *target = argv[1];
        int mode = -1;
        const char *sceneOpt = "all";
        uint32_t iters = 5u;
        const char *outPath = NULL;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
                mode = atoi(argv[++i]) ? 1 : 0;
            } else if (strcmp(argv[i], "--scene") == 0 && i + 1 < argc) {
                sceneOpt = argv[++i];
            } else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
                int v = atoi(argv[++i]);
                iters = v > 0 ? (uint32_t)v : 1u;
            } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
                outPath = argv[++i];
            } else {
                fprintf(stderr, "Unknown argument: %s\n", argv[i]);
                return 2;
            }
        }
        if (mode >= 0) {
            return runSingleMode(target, mode, sceneOpt, iters, outPath);
        }

        const char *tmp = getenv("TMPDIR");
        if (!tmp || !tmp[0]) tmp = "/tmp";
        char p0[512], p1[512];
        snprintf(p0, sizeof(p0), "%s/rt-bench-m0-%d.bin", tmp, (int)getpid());
        snprintf(p1, sizeof(p1), "%s/rt-bench-m1-%d.bin", tmp, (int)getpid());

        int rc = spawnMode(argv[0], target, 0, sceneOpt, iters, p0);
        if (rc == 0) rc = spawnMode(argv[0], target, 1, sceneOpt, iters, p1);
        if (rc == 0) rc = compareABFiles(p0, p1);
        unlink(p0);
        unlink(p1);
        if (rc == 0) printf("RT_PIPELINE_BENCH_PASS\n");
        return rc;
    }
}
