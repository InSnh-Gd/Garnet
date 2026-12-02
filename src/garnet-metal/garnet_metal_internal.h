/*
 * garnet_metal_internal.h - Slim cross-TU ObjC ABI coordination header for GarnetMetal.
 * Exposes the RDNA4R facade struct and GARNET_INTERNAL_EXTERN entry points consumed by
 * the 21+ untouched native Metal 3/4/RT/MetalFX/ICB/Arguments ObjC compilation units,
 * backed internally by the Pure C11 Core modules (core/gm_*.{h,c}).
 */
#ifndef GARNET_METAL_INTERNAL_H
#define GARNET_METAL_INTERNAL_H

#ifndef GARNET_METAL_MODULAR_BUILD
#define GARNET_INTERNAL        static
#define GARNET_INTERNAL_EXTERN static
#else
#define GARNET_INTERNAL        __attribute__((visibility("hidden")))
#define GARNET_INTERNAL_EXTERN extern __attribute__((visibility("hidden")))
#endif

#ifndef RDNA4_LAZY
#define RDNA4_LAZY 1
#endif
#ifndef RDNA4_9D
#define RDNA4_9D 1
#endif
#ifndef RDNA4_RELEASE
#define RDNA4_RELEASE 0
#endif

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <IOKit/IOKitLib.h>
#import <objc/runtime.h>
#import <objc/message.h>
#endif

#include <vulkan/vulkan.h>

#include "core/gm_common.h"
#include "core/gm_gate_policy.h"
#include "core/gm_vk_device.h"
#include "core/gm_memory_pool.h"
#include "core/gm_managed_lifecycle.h"
#include "core/gm_texture_format.h"
#include "core/gm_surface_display.h"
#include "core/gm_shader_xlate.h"
#include "core/gm_pipeline_core.h"
#include "core/gm_binding_encode.h"
#include "core/gm_command_sched.h"
#include "core/gm_render_compute_encode.h"
#include "core/gm_states_residency.h"

#include "garnet_devcaps.h"
#include "garnet_gate.h"
#include "garnet_xlate_v4.h"
#include "garnet_xlate_v4_bind.h"
#include "garnet_heapalloc.h"
#include "garnet_heap_backing.h"
#include "garnet_pool.h"
#include "garnet_impcache.h"
#include "garnet_vram_surf.h"
#include "garnet_dispflip.h"
#include "garnet_drawcache.h"
#include "garnet_depth.h"
#include "garnet_intfmt.h"
#include "garnet_texdesc.h"
#include "garnet_nocopy.h"
#include "garnet_gpl.h"
#include "garnet_gpl_cache.h"
#include "garnet_async_pso.h"
#include "garnet_t1.h"
#include "garnet_occ.h"
#include "garnet_ledger.h"
#include "garnet_ioalias.h"
#include "garnet_cblog.h"
#include "garnet_plane.h"
#include "garnet_scanabi.h"
#include "garnet_msl_cache.h"
#include "garnet_census.h"

/* Shared logging macro (quiet in release builds). */
#if RDNA4_RELEASE
#define RDNA4LOG(...) ((void)0)
#else
#define RDNA4LOG(...) rdna4_verbose_log(__VA_ARGS__)
#endif

/* Shared resource ivars macro used by native Metal 3/4/RT/VFT resource subclasses. */
#define RDNA4_RES_IVARS \
    id _hpHeap; \
    NSUInteger _hpOff; \
    NSUInteger _hpSize; \
    NSUInteger _hpBindOff; \
    NSUInteger _hpPhysSize; \
    uint64_t _hpId; \
    uint64_t _hpLease; \
    id _hpBlk; \
    BOOL _hpDedicated; \
    BOOL _aliasable; \
    NSUInteger _purgeState; \
    uint64_t _resUid;

#define RDNA4_RESOURCE_SPI \
    - (id)heap { return _hpHeap; } \
    - (NSUInteger)heapOffset { return _hpOff; } \
    - (BOOL)isAliasable { return _aliasable; } \
    - (void)makeAliasable { _aliasable = YES; } \
    - (NSUInteger)setPurgeableState:(NSUInteger)st { \
        uint32_t cur = (uint32_t)_purgeState; \
        uint32_t prev = gm_heap_set_purgeable(&cur, (uint32_t)st); \
        _purgeState = (NSUInteger)cur; \
        return (NSUInteger)prev; \
    } \
    - (BOOL)isPurgeable { return _purgeState == GM_PURGEABLE_VOLATILE || _purgeState == GM_PURGEABLE_EMPTY; } \
    - (int)setOwnerWithIdentity:(uint32_t)o { (void)o; return 0; } \
    - (BOOL)doesAliasResource:(id)o { return o == self; } \
    - (BOOL)doesAliasAnyResources:(const id __unsafe_unretained *)o count:(NSUInteger)n { \
        for (NSUInteger i = 0; i < n; i++) if (o[i] == self) return YES; return NO; \
    } \
    - (BOOL)doesAliasAllResources:(const id __unsafe_unretained *)o count:(NSUInteger)n { \
        for (NSUInteger i = 0; i < n; i++) if (o[i] != self) return NO; return n > 0; \
    } \
    - (BOOL)isComplete { return YES; } \
    - (BOOL)isWriteComplete { return YES; } \
    - (void)waitUntilComplete {} \
    - (NSUInteger)protectionOptions { return 0; } \
    - (int)responsibleProcess { return 0; } \
    - (void)setResponsibleProcess:(int)p { (void)p; } \
    - (NSUInteger)unfilteredResourceOptions { return 0; } \
    - (uint64_t)uniqueIdentifier { return _resUid; }

/* Compact memory allocation handle bridged to gm_mem_alloc_t. */
typedef struct {
    VkDeviceMemory mem;
    VkDeviceSize   off;
    VkDeviceSize   size;
    uint32_t       mt;
    void          *map;
    BOOL           pooled;
    BOOL           devLocal;
    BOOL           hostImported;
    BOOL           readOnly;
    gm_mem_alloc_t core;
} RDNA4Mem;

/* Format record bridged to gm_fmt_info_t. */
typedef struct {
    uint32_t           mtl;
    VkFormat           vk;
    VkFormat           srgb;
    VkFormat           storageVk;
    uint8_t            bpp;
    uint8_t            blockDim;
    uint8_t            channels;
    uint32_t           flags;
    VkImageAspectFlags viewAspect;
    VkImageAspectFlags barrierAspect;
    VkImageAspectFlags copyAspect;
} RDNA4Fmt;

#define RDNA4F_A8 (1u << 0)
#define RDNA4F_BC (1u << 1)

/* Dynamic render state dirty bits (used by native test-gpl.c / test-vkpool.c / render encoder). */
enum {
    GARNET_DYN_RAST      = (1u << 0),
    GARNET_DYN_DEPTH     = (1u << 1),
    GARNET_DYN_STENCIL_M = (1u << 2),
    GARNET_DYN_DS_OP     = (1u << 3),
    GARNET_DYN_ALL       = 0xFFu,
};

/* Global pool facade (read by native .m units). */
typedef struct {
    BOOL on;
    BOOL bmr2;
    gm_memory_pool_t core;
} RDNA4PoolFacade;

/* Global runtime facade RDNA4R (exact 90+ capability/handle fields read by untouched native .m units). */
typedef struct {
    BOOL ok;
    VkInstance inst;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkQueue q;
    uint32_t qfi;
    pthread_mutex_t qlock;
    VkQueue computeQ;
    uint32_t computeQfi;
    pthread_mutex_t computeQlock;
    VkCommandPool opool;
    VkPipelineCache pc;
    VkPhysicalDeviceLimits lim;
    VkPhysicalDeviceMemoryProperties mp;

    uint32_t vkApiVersion;
    unsigned vulkan14Paths;
    BOOL asyncComputeOn;
    BOOL bufferAddress;
    uint32_t descriptorLimits;
    uint32_t maxPerSetDescriptors;
    BOOL pushDescExt;
    uint32_t maxPushDesc;
    BOOL nullDescriptors;
    BOOL unifiedLayouts;
    BOOL variablePointers;
    BOOL scalarBlockLayout;
    BOOL maintenance4;
    BOOL synchronization2;
    PFN_vkCmdPipelineBarrier2 cmdPipelineBarrier2;
    PFN_vkCmdPushDescriptorSetKHR cmdPushDescSet;
    BOOL vulkanMemoryModel;
    BOOL vulkanMemoryModelDeviceScope;
    BOOL shaderInt64;
    BOOL shaderFloat16;
    BOOL shaderInt8;
    BOOL shaderIntegerDotProduct;
    BOOL storageBuffer16BitAccess;
    BOOL storageBuffer8BitAccess;
    BOOL storageImageExtFormats;
    BOOL storageImageReadWithoutFormat;
    BOOL storageImageWriteWithoutFormat;
    uint32_t subgroupSize;
    BOOL subgroupSizeControl;
    BOOL computeFullSubgroups;
    uint32_t minSubgroupSize;
    uint32_t maxSubgroupSize;
    BOOL computeDerivativesLinear;
    BOOL computeDerivativesQuads;
    BOOL tessellation;
    uint32_t maxTessPatchSize;
    BOOL objectShader;
    BOOL meshShader;
    BOOL accelStruct;
    BOOL tracePipeline;
    BOOL multiLevelRayTracing;
    BOOL gpuArgumentTables;
    BOOL dgcOn;
    BOOL dgcComputeIesOn;
    uint32_t dgcMaxPipelines;
    uint32_t dgcMaxSequences;
    uint32_t dgcMaxStride;
    uint32_t dgcMaxTokenOffset;
    uint32_t dgcMaxTokens;
    BOOL calibratedTimestamps;
    BOOL timestampComputeAndGraphics;
    float timestampPeriod;
    uint32_t timestampValidBits;
    BOOL fsrSearchWave;
    BOOL depthClamp;
    BOOL dualSrcBlend;
    BOOL fillModeNonSolid;
    BOOL indirectFirstInstance;
    uint32_t maxViewports;
    BOOL multiDrawIndirect;
    BOOL orderedColorAccess;
    BOOL pipelineCreationFeedback;
    BOOL sampleLocationsExt;
    uint32_t sampleLocationCounts;
    BOOL tensorMatrixWave32;

    /* Dynamic state 3 / extended dynamic state dispatch pointers. */
    PFN_vkCmdSetCullMode cmdSetCullMode;
    PFN_vkCmdSetFrontFace cmdSetFrontFace;
    PFN_vkCmdSetPrimitiveTopology cmdSetPrimitiveTopology;
    PFN_vkCmdSetPrimitiveRestartEnable cmdSetPrimitiveRestartEnable;
    PFN_vkCmdSetPolygonModeEXT cmdSetPolygonMode;
    PFN_vkCmdSetDepthClampEnableEXT cmdSetDepthClampEnable;
    PFN_vkCmdSetDepthTestEnable cmdSetDepthTestEnable;
    PFN_vkCmdSetStencilOp cmdSetStencilOp;

    /* Ray tracing & Device Generated Commands function pointers. */
    PFN_vkCmdTraceRaysKHR cmdTraceRays;
    PFN_vkCreateRayTracingPipelinesKHR createTracePipeline;
    PFN_vkGetRayTracingShaderGroupHandlesKHR traceGroupHandles;
    VkPhysicalDeviceRayTracingPipelinePropertiesKHR traceProperties;
    uint32_t traceLimits;

    PFN_vkCmdExecuteGeneratedCommandsEXT vkCmdExecuteGeneratedCommandsEXT;
    PFN_vkCmdPreprocessGeneratedCommandsEXT vkCmdPreprocessGeneratedCommandsEXT;
    PFN_vkCreateIndirectCommandsLayoutEXT vkCreateIndirectCommandsLayoutEXT;
    PFN_vkCreateIndirectExecutionSetEXT vkCreateIndirectExecutionSetEXT;
    PFN_vkDestroyIndirectCommandsLayoutEXT vkDestroyIndirectCommandsLayoutEXT;
    PFN_vkDestroyIndirectExecutionSetEXT vkDestroyIndirectExecutionSetEXT;
    PFN_vkGetGeneratedCommandsMemoryRequirementsEXT vkGetGeneratedCommandsMemoryRequirementsEXT;
    PFN_vkUpdateIndirectExecutionSetPipelineEXT vkUpdateIndirectExecutionSetPipelineEXT;

    /* Pure C11 Core engines owned by runtime facade. */
    gm_vk_device_t        coreDev;
    gm_managed_mgr_t      managedMgr;
    gm_pipeline_mgr_t     pipeMgr;
    gm_sampler_mgr_t      samplerMgr;
    gm_shader_xlate_ctx_t xlateCtx;
    gm_bindless_heap_t    bindlessHeap;
    gm_cache_tier_plan_t  cachePlan;
    char                  osVersion[64];
    char                  radvUuid8[16];
} RDNA4RuntimeFacade;

GARNET_INTERNAL_EXTERN RDNA4RuntimeFacade RDNA4R;
GARNET_INTERNAL_EXTERN RDNA4PoolFacade RDNA4P;
GARNET_INTERNAL_EXTERN RDNA4PoolFacade RDNA4PB;

GARNET_INTERNAL_EXTERN _Atomic uint64_t rdna4_alloc_total;
GARNET_INTERNAL_EXTERN _Atomic uint64_t rdna4_vram_alloc_total;
GARNET_INTERNAL_EXTERN _Atomic int      rdna4_submit_fault;
GARNET_INTERNAL_EXTERN PFN_vkCmdSetSampleLocationsEXT rdna4_vkCmdSetSampleLocationsEXT;
GARNET_INTERNAL_EXTERN struct rdna4t1_global T1;

/* Core runtime helpers (GARNET_INTERNAL_EXTERN). */
GARNET_INTERNAL_EXTERN const char *garnet_getenv(const char *primary, const char *fallback);
GARNET_INTERNAL_EXTERN BOOL rdna4_is_ws(void);
GARNET_INTERNAL_EXTERN BOOL rdna4_allow(void);
GARNET_INTERNAL_EXTERN rdna4dc_caps rdna4_device_caps(void);
GARNET_INTERNAL_EXTERN rdna4dc_metal3_caps rdna4_metal3_caps(void);
GARNET_INTERNAL_EXTERN BOOL rdna4_radv_open(NSError **err);
GARNET_INTERNAL_EXTERN void rdna4_quarantine(id obj, VkResult fault);
GARNET_INTERNAL_EXTERN uint64_t rdna4_now(void);
GARNET_INTERNAL_EXTERN uint64_t rdna4_resource_uid(_Atomic uint64_t *slot);
GARNET_INTERNAL_EXTERN uint64_t rdna4_managed_any_dirty_count(void);
GARNET_INTERNAL_EXTERN void rdna4_verbose_log(const char *fmt, ...);
GARNET_INTERNAL_EXTERN int  rdna4_find_mem(uint32_t bits, VkMemoryPropertyFlags req);
GARNET_INTERNAL_EXTERN void rdna4_requirements2(VkBuffer buf, VkImage img,
                                                VkMemoryRequirements *mrOut,
                                                BOOL *prefersDed, BOOL *requiresDed,
                                                BOOL isImage);
GARNET_INTERNAL_EXTERN VkDeviceAddress rdna4_vkGetBufferAddress(VkDevice dev,
                                                                const VkBufferDeviceAddressInfo *info);
GARNET_INTERNAL_EXTERN BOOL rdna4_oneshot(NSError **err, void (^block)(VkCommandBuffer cmd), BOOL *unresolved);
GARNET_INTERNAL_EXTERN void rdna4_full_barrier(VkCommandBuffer cmd);
GARNET_INTERNAL_EXTERN void rdna4_host_visibility_barrier(VkCommandBuffer cmd);
GARNET_INTERNAL_EXTERN void rdna4_qlock(void);
GARNET_INTERNAL_EXTERN void rdna4_qunlock(void);
GARNET_INTERNAL_EXTERN void rdna4_compute_qlock(void);
GARNET_INTERNAL_EXTERN void rdna4_compute_qunlock(void);
GARNET_INTERNAL_EXTERN PFN_vkVoidFunction rdna4_gipa(VkInstance inst, const char *name);
GARNET_INTERNAL_EXTERN void rdna4_pc_maybe_save_after_compile(uint64_t elapsedNs, const char *reason);
GARNET_INTERNAL_EXTERN void rdna4_pc_save(const char *reason);
GARNET_INTERNAL_EXTERN void rdna4_dp_prewarm(unsigned depth);
GARNET_INTERNAL_EXTERN void rdna4_schedule_kick(void);
GARNET_INTERNAL_EXTERN void rdna4_note_gfx_or_rt_encoded(void);
GARNET_INTERNAL_EXTERN NSString *rdna4_sha256hex(NSData *data);
GARNET_INTERNAL_EXTERN const RDNA4Fmt *rdna4_fmt(NSUInteger pf);
GARNET_INTERNAL_EXTERN const RDNA4Fmt *rdna4_fmt_ds(NSUInteger pf);
GARNET_INTERNAL_EXTERN VkFormatFeatureFlags rdna4_fmt_feats(const RDNA4Fmt *f);
GARNET_INTERNAL_EXTERN VkPrimitiveTopology rdna4_topo(NSUInteger mtlPrim);
GARNET_INTERNAL_EXTERN uint32_t rdna4_ms_mask(void);

static inline int rdna4pc_over_cap(size_t bytes, size_t cap) {
    return (cap > 0u && bytes > cap) ? 1 : 0;
}

static inline void rdna4pc_derive_key_v3(uint32_t vendor_id, uint32_t device_id,
                                         const uint8_t *uuid, size_t uuid_len,
                                         char *out, size_t out_cap) {
    if (!out || out_cap < 65u) return;
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    gm_sha256_update(&ctx, &vendor_id, sizeof(vendor_id));
    gm_sha256_update(&ctx, &device_id, sizeof(device_id));
    if (uuid && uuid_len) gm_sha256_update(&ctx, uuid, uuid_len);
    uint8_t dig[32];
    gm_sha256_final(&ctx, dig);
    gm_hex_encode(dig, 32u, out);
}

#ifdef __OBJC__
@class GarnetDevice;
@class RDNA4Buffer;
@class RDNA4Texture;
@class RDNA4Heap;
@class RDNA4HeapBacking;
@class RDNA4CommandQueue;
@class RDNA4CommandBuffer;
@class RDNA4CommandSegment;
@class RDNA4RenderEncoder;
@class RDNA4ComputeEncoder;
@class RDNA4BlitEncoder;
@class RDNA4RenderPipelineState;
@class RDNA4ComputePipelineState;
@class RDNA4ResourceBindings;
@class RDNA4SamplerState;
@class RDNA4SamplerStorage;
@class RDNA4DepthStencilState;
@class RDNA4Fence;
@class RDNA4FenceCheckpoint;
@class RDNA4ResidencySet;
@class RDNA4ResidencySnapshot;
@class RDNA4LinkCtx;

GARNET_INTERNAL_EXTERN NSError *rdna4_err(NSInteger code, NSString *msg);
GARNET_INTERNAL_EXTERN void rdna4_add_protocols(Class cls, const char * const *names, size_t count, const char *tag);
GARNET_INTERNAL_EXTERN NSString *rdna4_fn_sha(id<MTLFunction> fn);
GARNET_INTERNAL_EXTERN NSData *rdna4_fn_bitcode_data(id<MTLFunction> fn);
GARNET_INTERNAL_EXTERN BOOL rdna4_number_u64(CFTypeRef value, uint64_t *out);

/* Resource & sync cross-TU helpers. */
GARNET_INTERNAL_EXTERN RDNA4Buffer *rdna4_mtl4_lookup_buffer(id dev, uint64_t gpuAddr, uint64_t reqBytes, VkDeviceSize *outOff);
GARNET_INTERNAL_EXTERN id rdna4_mtl4_indirect_buffer(id dev, uint64_t gpuAddr, uint64_t reqBytes, VkDeviceSize *outOff);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_v4_lookup_texture(uint64_t resId, id dev);
GARNET_INTERNAL_EXTERN RDNA4SamplerState *rdna4_v4_lookup_sampler(uint64_t resId, id dev);
GARNET_INTERNAL_EXTERN uint64_t rdna4_v4_texture_resource_id(RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN void rdna4_v4_texture_release(RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN uint64_t rdna4_v4_register_sampler_state(RDNA4SamplerState *smp, uint64_t token);
GARNET_INTERNAL_EXTERN uint64_t rdna4_v4_sampler_storage_resource_id(RDNA4SamplerStorage *st);
GARNET_INTERNAL_EXTERN void rdna4_v4_release_constexpr_sampler(uint32_t idx, VkSampler samp);
GARNET_INTERNAL_EXTERN uint64_t rdna4_fence_take(RDNA4Fence *f);
GARNET_INTERNAL_EXTERN void rdna4_fence_give(VkFence f);
GARNET_INTERNAL_EXTERN BOOL rdna4_fence_wait_serial(uint64_t serial, uint64_t timeoutNs);
GARNET_INTERNAL_EXTERN BOOL rdna4_event_is_shared(id ev);
GARNET_INTERNAL_EXTERN uint64_t rdna4_event_value(id ev);
GARNET_INTERNAL_EXTERN void rdna4_event_set_value(id ev, uint64_t val);
GARNET_INTERNAL_EXTERN BOOL rdna4_event_failed(id ev, uint64_t val);
GARNET_INTERNAL_EXTERN void rdna4_event_fail_signals(NSArray *unsignaled);
GARNET_INTERNAL_EXTERN void rdna4_tex_to(VkCommandBuffer cmd, RDNA4Texture *tex, VkImageLayout layout);
GARNET_INTERNAL_EXTERN void rdna4_tex_to_compute(VkCommandBuffer cmd, RDNA4Texture *tex, VkImageLayout layout);
GARNET_INTERNAL_EXTERN VkImageLayout rdna4_use_layout(RDNA4Texture *tex, VkImageLayout wanted);
GARNET_INTERNAL_EXTERN BOOL rdna4_is_identity_map(const VkComponentMapping *cm);
GARNET_INTERNAL_EXTERN VkComponentMapping rdna4_view_map(const RDNA4Fmt *f, MTLTextureSwizzleChannels swz);
GARNET_INTERNAL_EXTERN BOOL rdna4_ios_touch(RDNA4CommandBuffer *cb, RDNA4Texture *t,
                                            BOOL inEnc, BOOL writable, void (^endPass)(void));
GARNET_INTERNAL_EXTERN void rdna4_ios_usek(RDNA4CommandBuffer *cb, RDNA4Texture *t,
                                           BOOL inEnc, BOOL writable, uint32_t workBits);
GARNET_INTERNAL_EXTERN VkResult rdna4_create_image_view(const VkImageViewCreateInfo *ci,
                                                        VkImageUsageFlags usage,
                                                        VkImageCreateFlags flags,
                                                        const RDNA4Fmt *fmt,
                                                        VkImageView *out);
GARNET_INTERNAL_EXTERN void rdna4_destroy_sampler(VkSampler smp, const VkAllocationCallbacks *alloc);
GARNET_INTERNAL_EXTERN BOOL rdna4_region_ok(RDNA4Texture *tex, MTLRegion r, NSUInteger mip,
                                            NSUInteger slice, const char *op);
GARNET_INTERNAL_EXTERN void rdna4_argument_note_dirty_range(id buffer, NSRange range);

typedef struct {
    VkImageCreateInfo create;
    const RDNA4Fmt *fmt;
} RDNA4HeapImagePlan;
GARNET_INTERNAL_EXTERN BOOL rdna4_heap_image_plan_make(MTLTextureDescriptor *d, BOOL forHeap,
                                                       RDNA4HeapImagePlan *plan, NSError **err);

/* Shader translation cross-TU helpers (implemented in garnet_shaders.m). */
GARNET_INTERNAL_EXTERN BOOL rdna4x_active(void);
GARNET_INTERNAL_EXTERN uint64_t rdna4_v4_device_profile(void);
GARNET_INTERNAL_EXTERN BOOL rdna4x_v4_profile_fingerprint(uint8_t out32[32]);
GARNET_INTERNAL_EXTERN NSString *rdna4x_v4_user_dir(void);
GARNET_INTERNAL_EXTERN BOOL rdna4x_v4_ensure_xlib(NSError **err);
GARNET_INTERNAL_EXTERN int rdna4x_run_on_worker_stack(void *(*fn)(void *), void *arg);
GARNET_INTERNAL_EXTERN BOOL rdna4x_translate_fn_with_error(id<MTLFunction> fn, const char *role,
                                                           uint64_t deadlineNs, NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4x_v4_translate_render_pair(id descriptor,
                                                            NSData **vsSpv, NSData **fsSpv,
                                                            NSData **vsMetaData, NSData **fsMetaData,
                                                            NSError **err);
GARNET_INTERNAL_EXTERN void rdna4x_linkage_compute(id desc);
GARNET_INTERNAL_EXTERN void rdna4x_linkage_render(id desc);
GARNET_INTERNAL_EXTERN void rdna4_lk_install(uint32_t stage, RDNA4LinkCtx *ctx);
GARNET_INTERNAL_EXTERN RDNA4LinkCtx *rdna4_lk_for(id<MTLFunction> fn);
GARNET_INTERNAL_EXTERN NSError *rdna4_lk_error(id<MTLFunction> fn);
static inline void rdna4_lk_scope_cleanup(int *unused) {
    (void)unused;
    rdna4_lk_install(0u, nil);
    rdna4_lk_install(1u, nil);
    rdna4_lk_install(2u, nil);
}
#define RDNA4_LK_SCOPE __attribute__((cleanup(rdna4_lk_scope_cleanup))) int _rdna4_lk_guard = 0
GARNET_INTERNAL_EXTERN NSData *rdna4_function_reflection_data(id<MTLFunction> fn);
GARNET_INTERNAL_EXTERN void rdna4_present_iosurface(IOSurfaceRef surf, uint64_t presentSerial);
GARNET_INTERNAL_EXTERN id rdna4x_prop(id obj, const char *selName);
GARNET_INTERNAL_EXTERN BOOL rdna4x_bool_prop(id obj, const char *selName);
GARNET_INTERNAL_EXTERN BOOL rdna4x_array_nonempty(id obj, const char *key);
GARNET_INTERNAL_EXTERN BOOL rdna4x_file_path(char *out, size_t cap, const char *dir,
                                             const char *sha, const char *ext);
GARNET_INTERNAL_EXTERN BOOL rdna4x_file_uuid(const char *path, uint8_t uuidOut[16]);

/* Core ObjC Resource Interfaces (thin ABI shells over gm_* C11 state). */
@interface RDNA4Buffer : _MTLResource {
@public
    id _dev;
    NSString *_lbl;
    NSUInteger _len;
    NSUInteger _sm;
    NSUInteger _cm;
    NSUInteger _hz;
    VkBuffer _buf;
    RDNA4Mem _mem;
    VkDeviceAddress _va;
    void *_ptr;
    void *_origHostPtr;
    BOOL _hostReadOnly;
    BOOL _isImported;
    BOOL _hasManaged;
    NSUInteger _heapOff;
    uint64_t _heapAllocId;
    void (^_deallocator)(void *pointer, NSUInteger length);
    gm_managed_buf_t _managed;
    RDNA4_RES_IVARS
}
- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                         bytes:(const void *)bytes noCopy:(BOOL)noCopy readOnly:(BOOL)ro
                          heap:(RDNA4Heap *)heap;
- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                          heap:(RDNA4Heap *)heap placementOffset:(NSUInteger)offset;
- (id)device;
- (NSUInteger)length;
- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts error:(NSError **)err;
- (void *)contents;
- (uint64_t)gpuAddress;
- (uint64_t)rdna4InternalGpuAddress;
- (VkBuffer)vkBuffer;
- (VkDeviceSize)rdna4VkOffset;
- (uint32_t)rdna4BackingGen;
- (BOOL)rdna4HostReadOnly;
- (BOOL)rdna4ManagedDual;
- (void)didModifyRange:(NSRange)range;
- (void)rdna4NotePreEncodeWrite:(BOOL)isWrite optimalTex:(BOOL)isOptTex;
@end

@interface RDNA4Texture : _MTLResource {
@public
    id _dev;
    NSString *_lbl;
    MTLTextureType _tt;
    MTLPixelFormat _pf;
    NSUInteger _w, _h, _d, _mips, _arr, _samples, _usage, _sm;
    VkImage _img;
    VkImageView _view;
    VkImageLayout _layout;
    RDNA4Mem _mem;
    IOSurfaceRef _ios;
    uint32_t _iosId;
    NSUInteger _iosPlane;
    NSUInteger _iosBpr;
    BOOL _iosLinear;
    BOOL _hostReadOnly;
    BOOL _isView;
    BOOL _framebufferOnly;
    NSUInteger _parentLevel;
    NSUInteger _parentSlice;
    NSUInteger _bufOff;
    NSUInteger _bufBpr;
    RDNA4Texture *_parentTex;
    RDNA4Buffer *_parentBuf;
    RDNA4Buffer *_iosStaging;
    uint32_t _swizzlePacked;
    uint64_t _vsId;
    uint64_t _v4ResId;
    uint64_t _heapAllocId;
    RDNA4_RES_IVARS
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap error:(NSError **)err;
- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap
               placementOffset:(NSUInteger)offset error:(NSError **)err;
- (id)device;
- (MTLTextureType)textureType;
- (MTLPixelFormat)pixelFormat;
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)depth;
- (NSUInteger)mipmapLevelCount;
- (NSUInteger)arrayLength;
- (NSUInteger)sampleCount;
- (MTLTextureUsage)usage;
- (VkImage)vkImage;
- (VkImageView)vkView;
- (BOOL)rdna4IsIOS;
- (BOOL)rdna4IOSLinear;
- (BOOL)rdna4HostReadOnly;
@end

@interface RDNA4Heap : _MTLHeap {
@public
    id _dev;
    NSString *_lbl;
    NSUInteger _size;
    NSUInteger _sm;
    NSUInteger _cm;
    NSUInteger _hz;
    NSUInteger _type;
    NSHashTable *_members;
    gm_heap_alloc_t _alloc;
    gm_heap_placement_t _placement;
    RDNA4Mem _backing;
    RDNA4HeapBacking *_hb;
    NSUInteger _purgeState;
}
- (id)device;
- (NSUInteger)size;
- (NSUInteger)usedSize;
- (NSUInteger)currentAllocatedSize;
- (MTLStorageMode)storageMode;
- (MTLHeapType)type;
- (void)rdna4TrackResource:(id)resource;
- (void)rdna4EvictRetiredBlocksLocked;
@end

@interface RDNA4HeapBacking : NSObject {
@public
    BOOL _handleOpen;
    BOOL _detached;
    RDNA4Mem _mem;
}
@end

@interface RDNA4SamplerState : NSObject {
@public
    id _dev;
    NSString *_lbl;
    VkSampler _smp;
    gm_sampler_key_t _key;
    uint64_t _v4ResId;
}
- (VkSampler)vkSampler;
- (uint64_t)rdna4ResourceId;
@end

@interface RDNA4DepthStencilState : NSObject {
@public
    id _dev;
    NSString *_lbl;
    gm_depth_stencil_state_t _state;
}
- (const gm_depth_stencil_state_t *)rdna4State;
@end

@interface RDNA4Fence : NSObject {
@public
    id _dev;
    NSString *_lbl;
    _Atomic uint64_t _serial;
}
@end

@interface RDNA4FenceCheckpoint : NSObject {
@public
    uint64_t _serial;
    BOOL _ready;
    BOOL _failed;
}
@end

@interface RDNA4ResidencySnapshot : NSObject {
@public
    gm_residency_snapshot_t _core;
    NSArray *_retainedAllocs;
    NSArray *_nonAsyncTextures;
    NSArray *_heaps;
}
- (BOOL)rdna4NeedsPerDispatchScan;
- (uint64_t)rdna4Generation;
@end

@interface RDNA4ResidencySet : NSObject {
@public
    id _dev;
    NSString *_lbl;
    pthread_mutex_t _mu;
    rdna4rs_set_t _set;
    NSMutableDictionary<NSNumber *, id> *_stagedObjs;
    NSMutableDictionary<NSNumber *, id> *_committedObjs;
    RDNA4ResidencySnapshot *_snapshot;
}
- (RDNA4ResidencySnapshot *)rdna4Snapshot;
@end

@interface GarnetDevice : MTLIOAccelDevice {
@public
    NSString *_name;
    uint64_t _regId;
    rdna4dc_caps _caps;
    BOOL _ws;
    BOOL _gpuReady;
    garnet_msl_cache_t _mslCache;
    pthread_mutex_t _mslMu;
    char _mslDeviceTag[96];
    char _mslCacheDir[GM_XLATE_PATH_MAX];
}
+ (instancetype)sharedGarnetDevice;
@end
#define RDNA4_COMPUTE_ICB_ENABLED 1

@interface RDNA4ComputePipelineState (RDNA4ComputeICBInternal)
- (BOOL)rdna4PrepareICBGPUVariant:(NSError **)err;
- (uint64_t)rdna4ICBToken;
@end

#endif /* __OBJC__ */

#endif /* GARNET_METAL_INTERNAL_H */
