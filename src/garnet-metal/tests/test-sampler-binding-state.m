// Host-side sampler binding fixture for the tier-2 binding model.
//
// This file includes the real GarnetDevice.m. It mocks only Vulkan sampler
// creation/destruction via RDNA4R.coreDev.vk and installs a small command-buffer
// probe into real encoder objects through test-only categories. That keeps
// encoder setup out of the Vulkan render-pass path while calling production
// setters against gm_sampler_mgr_t / RDNA4SamplerState.
//
// Build standalone with -DRDNA4_SAMPLER_BINDING_ORACLE_ONLY to run only the
// fixed CPU texture oracle.

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
static unsigned oracleCases;

static int require(int ok, const char *message) {
    checks++;
    if (!ok) {
        fprintf(stderr, "SAMPLER_BINDING_STATE_FAIL %s\n", message);
        exit(1);
    }
    return 1;
}

#include "test-sampler-pattern-oracle.h"

#ifndef RDNA4_SAMPLER_BINDING_ORACLE_ONLY

#include "GarnetDevice.m"

static unsigned bindingCases;
static unsigned setterCases;
static unsigned mappingCases;
static unsigned wrappedRejects;

@interface RDNA4BindingStateProbe : NSObject {
@public
    unsigned argumentRetainCount;
    unsigned generalRetainCount;
    unsigned failureCount;
    BOOL failed;
    NSError *failureError;
    id __unsafe_unretained lastArgument;
}
- (void)rdna4RetainArgument:(id)object;
- (void)rdna4Retain:(id)object;
- (void)rdna4Fail:(NSError *)err;
- (NSError *)rdna4Error;
@end

@implementation RDNA4BindingStateProbe
- (void)rdna4RetainArgument:(id)object {
    argumentRetainCount++;
    lastArgument = object;
}
- (void)rdna4Retain:(id)object {
    (void)object;
    generalRetainCount++;
}
- (void)rdna4Fail:(NSError *)err {
    failureCount++;
    failed = YES;
    if (!failureError) failureError = err ?: [NSError new];
}
- (NSError *)rdna4Error { return failed ? failureError : nil; }
@end

@interface RDNA4RenderEncoder (BindingStateTestAccess)
- (void)rdna4BindingTestInstallCommandBuffer:(id)commandBuffer;
- (void)rdna4BindingTestCleanup;
- (RDNA4StageState *)rdna4BindingTestFragmentStage;
- (RDNA4StageState *)rdna4BindingTestVertexStage;
- (NSUInteger)rdna4BindingTestFragmentMask;
- (NSUInteger)rdna4BindingTestVertexMask;
@end

@implementation RDNA4RenderEncoder (BindingStateTestAccess)
- (void)rdna4BindingTestInstallCommandBuffer:(id)commandBuffer {
    _cb = (RDNA4CommandBuffer *)commandBuffer;
    if (!_pb) {
        _pb = (gm_render_pass_buf_t *)calloc(1u, sizeof(gm_render_pass_buf_t));
        _pbOwned = (_pb != NULL);
    }
    (void)[self rdna4EnsureScratch];
}
- (void)rdna4BindingTestCleanup {
    _cb = nil;
    if (_pb) {
        if (_pbOwned) free(_pb);
        _pb = NULL;
        _pbOwned = NO;
    }
    if (_sc) {
        if (_scOwned) free(_sc);
        _sc = NULL;
        _scOwned = NO;
    }
}
- (RDNA4StageState *)rdna4BindingTestFragmentStage {
    RDNA4RenderScratch *sc = [self rdna4EnsureScratch];
    return sc ? &sc->sf : NULL;
}
- (RDNA4StageState *)rdna4BindingTestVertexStage {
    RDNA4RenderScratch *sc = [self rdna4EnsureScratch];
    return sc ? &sc->sv : NULL;
}
- (NSUInteger)rdna4BindingTestFragmentMask {
    return _pb ? (NSUInteger)_pb->fslots.samp_mask : 0u;
}
- (NSUInteger)rdna4BindingTestVertexMask {
    return _pb ? (NSUInteger)_pb->vslots.samp_mask : 0u;
}
@end

@interface RDNA4ComputeEncoder (BindingStateTestAccess)
- (void)rdna4BindingTestInstallCommandBuffer:(id)commandBuffer;
- (RDNA4StageState *)rdna4BindingTestStage;
@end

@implementation RDNA4ComputeEncoder (BindingStateTestAccess)
- (void)rdna4BindingTestInstallCommandBuffer:(id)commandBuffer {
    _cb = (RDNA4CommandBuffer *)commandBuffer;
}
- (RDNA4StageState *)rdna4BindingTestStage { return &_st; }
@end

@interface RDNA4SamplerState (BindingStateTestAccess)
- (VkSampler)rdna4TestCompareSampler;
@end

@implementation RDNA4SamplerState (BindingStateTestAccess)
- (VkSampler)rdna4TestCompareSampler { return _smpCmp; }
@end

enum { MaxMockSamplers = 512 };

static unsigned attempts;
static unsigned creates;
static unsigned normalCreates;
static unsigned comparisonCreates;
static unsigned destroys;
static unsigned lifetimeCreates;
static unsigned lifetimeDestroys;
static unsigned biasViolations;
static unsigned nextHandle;
static BOOL failNext;
static VkSamplerCreateInfo createInfos[MaxMockSamplers];
static VkSampler destroyed[MaxMockSamplers];

static NSUInteger allocationCount(void) {
    return (NSUInteger)RDNA4R.samplerMgr.actual_count;
}

static VkResult VKAPI_CALL createSampler(VkDevice device,
    const VkSamplerCreateInfo *info, const VkAllocationCallbacks *allocator,
    VkSampler *sampler) {
    (void)device;
    (void)allocator;
    require(info != NULL && sampler != NULL, "mock create arguments");
    require(attempts < MaxMockSamplers, "mock create history overflow");
    VkSamplerCreateInfo copy = *info;
    createInfos[attempts++] = copy;
    if (copy.mipLodBias != 0.0f) biasViolations++;
    if (copy.compareEnable) comparisonCreates++;
    else normalCreates++;
    if (failNext) {
        failNext = NO;
        *sampler = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    *sampler = (VkSampler)(uintptr_t)(0x9000u + nextHandle++);
    creates++;
    lifetimeCreates++;
    return VK_SUCCESS;
}

static void VKAPI_CALL destroySampler(VkDevice device, VkSampler sampler,
                                      const VkAllocationCallbacks *allocator) {
    (void)device;
    (void)allocator;
    require(sampler != VK_NULL_HANDLE, "mock destroy received a null sampler");
    require(destroys < MaxMockSamplers, "mock destroy history overflow");
    for (unsigned i = 0; i < destroys; ++i)
        require(destroyed[i] != sampler, "sampler destroyed twice");
    destroyed[destroys++] = sampler;
    lifetimeDestroys++;
}

static void syncMockCoreDevice(void) {
    RDNA4R.coreDev.dev = RDNA4R.dev;
    RDNA4R.coreDev.props.limits = RDNA4R.lim;
    RDNA4R.coreDev.vk.create_sampler = createSampler;
    RDNA4R.coreDev.vk.destroy_sampler = destroySampler;
    RDNA4R.coreDev.feats.sampler_anisotropy = RDNA4R.samplerAnisotropy ? true : false;
    RDNA4R.coreDev.feats.sampler_mirror_clamp = RDNA4R.samplerMirrorClamp ? true : false;
    RDNA4R.coreDev.feats.custom_border_colors = RDNA4R.customBorderColors ? true : false;
    RDNA4R.coreDev.feats.custom_border_color_without_format =
        RDNA4R.customBorderColorWithoutFormat ? true : false;
}

static void resetMockAndRegistry(void) {
    require(allocationCount() == 0, "backend sampler count was not empty before reset");
    gm_sampler_mgr_destroy(&RDNA4R.samplerMgr);
    attempts = creates = normalCreates = comparisonCreates = destroys = 0;
    failNext = NO;
    memset(createInfos, 0, sizeof createInfos);
    memset(destroyed, 0, sizeof destroyed);
    RDNA4R.lim.maxSamplerAnisotropy = 16.0f;
    RDNA4R.lim.maxSamplerAllocationCount = 256;
    RDNA4R.samplerAnisotropy = YES;
    RDNA4R.samplerMirrorClamp = NO;
    RDNA4R.customBorderColors = YES;
    RDNA4R.customBorderColorWithoutFormat = YES;
    syncMockCoreDevice();
    gm_sampler_mgr_init(&RDNA4R.samplerMgr, &RDNA4R.coreDev, 256u);
}

static MTLSamplerDescriptor *bindingDescriptor(void) {
    MTLSamplerDescriptor *descriptor = [MTLSamplerDescriptor new];
    descriptor.label = @"binding-state";
    descriptor.normalizedCoordinates = YES;
    descriptor.minFilter = MTLSamplerMinMagFilterLinear;
    descriptor.magFilter = MTLSamplerMinMagFilterLinear;
    descriptor.mipFilter = MTLSamplerMipFilterLinear;
    descriptor.sAddressMode = MTLSamplerAddressModeRepeat;
    descriptor.tAddressMode = MTLSamplerAddressModeClampToEdge;
    descriptor.rAddressMode = MTLSamplerAddressModeMirrorRepeat;
    descriptor.borderColor = MTLSamplerBorderColorOpaqueWhite;
    descriptor.compareFunction = MTLCompareFunctionLess;
    descriptor.lodMinClamp = 0.25;
    descriptor.lodMaxClamp = 12.5;
    descriptor.maxAnisotropy = 4;
    descriptor.supportArgumentBuffers = NO;
    return descriptor;
}

static RDNA4SamplerState *newSamplerState(MTLSamplerDescriptor *descriptor) {
    RDNA4SamplerState *state = [[RDNA4SamplerState alloc]
        initWithDevice:nil descriptor:descriptor];
    require(state != nil, "sampler state creation failed");
    return state;
}

static RDNA4RenderEncoder *newRenderTestEncoder(RDNA4BindingStateProbe *probe) {
    RDNA4RenderEncoder *encoder = [[RDNA4RenderEncoder alloc] init];
    require(encoder != nil, "render test encoder allocation failed");
    [encoder rdna4BindingTestInstallCommandBuffer:probe];
    return encoder;
}

static RDNA4ComputeEncoder *newComputeTestEncoder(RDNA4BindingStateProbe *probe) {
    RDNA4ComputeEncoder *encoder = [[RDNA4ComputeEncoder alloc] init];
    require(encoder != nil, "compute test encoder allocation failed");
    [encoder rdna4BindingTestInstallCommandBuffer:probe];
    return encoder;
}

static int bindingHasLODClamps(RDNA4SamplerBinding *binding, float min, float max) {
    return binding && binding->_key.lod_min_clamp == min && binding->_key.lod_max_clamp == max;
}

static void requireMockAndRegistryEmpty(void) {
    require(allocationCount() == 0, "sampler manager count leaked");
}

static void testVariantStorageRepresentations(void) {
    resetMockAndRegistry();
    @autoreleasepool {
        NSError *error = nil;
        MTLSamplerDescriptor *descriptor = bindingDescriptor();
        descriptor.supportArgumentBuffers = YES;
        RDNA4SamplerState *state = newSamplerState(descriptor);
        VkSampler baseHandle = [state vkSampler];
        require(baseHandle != VK_NULL_HANDLE, "base sampler handle");
        id identityBefore = [state rdna4ArgumentIdentity];
        require(identityBefore != nil, "base argument identity");

        RDNA4SamplerBinding *baseBinding = [state rdna4Binding:&error];
        require(baseBinding == state && error == nil &&
            [baseBinding vkSampler] == baseHandle,
            "base binding does not reuse state");
        require(createInfos[0].mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR,
            "base mip map mode is not linear");

        unsigned firstCreate = attempts;
        RDNA4SamplerBinding *first = [state
            rdna4BindingWithLODMinClamp:1.0f lodMaxClamp:3.0f error:&error];
        RDNA4SamplerBinding *same = [state
            rdna4BindingWithLODMinClamp:1.0f lodMaxClamp:3.0f error:&error];
        require(attempts == firstCreate + 3 &&
            createInfos[firstCreate].minLod == 1.0f &&
            createInfos[firstCreate].maxLod == 3.0f,
            "first variant backend LOD clamps do not match its override");
        unsigned otherCreate = attempts;
        RDNA4SamplerBinding *other = [state
            rdna4BindingWithLODMinClamp:2.0f lodMaxClamp:4.0f error:&error];
        require(attempts == otherCreate + 3 &&
            createInfos[otherCreate].minLod == 2.0f &&
            createInfos[otherCreate].maxLod == 4.0f,
            "second variant backend LOD clamps do not match its override");
        require(first != nil && same != nil && other != nil && error == nil,
            "per-binding LOD variant creation failed");
        require(bindingHasLODClamps(first, 1.0f, 3.0f) &&
            bindingHasLODClamps(same, 1.0f, 3.0f) &&
            bindingHasLODClamps(other, 2.0f, 4.0f),
            "variant key does not carry the binding LOD clamps");
        require([first vkSampler] == [same vkSampler],
            "equal LOD clamps did not reuse Vulkan sampler handle");
        require([other vkSampler] != [first vkSampler],
            "different LOD clamps reused one Vulkan sampler");

        VkSampler comparison = [first rdna4SamplerComparison:YES error:&error];
        require(comparison != VK_NULL_HANDLE && error == nil &&
            [same rdna4SamplerComparison:YES error:&error] == comparison &&
            [first rdna4TestCompareSampler] == comparison &&
            [first rdna4SamplerComparison:YES normalizedCoordinates:YES error:&error] == comparison &&
            [first rdna4SamplerComparison:NO error:&error] == [first vkSampler],
            "comparison representation mismatch");
        require(biasViolations == 0, "a creation used a non-zero mipLodBias");
        bindingCases += 6;

        first = nil;
        same = nil;
        other = nil;
        baseBinding = nil;
        require([state rdna4ArgumentIdentity] == identityBefore,
            "variant destruction changed the base argument identity");
        state = nil;
    }
    require(lifetimeCreates == lifetimeDestroys,
        "variant handles were not all destroyed");
    requireMockAndRegistryEmpty();
}

static void testBackendLODBounds(void) {
    resetMockAndRegistry();
    @autoreleasepool {
        NSError *error = nil;
        MTLSamplerDescriptor *baseDescriptor = bindingDescriptor();
        baseDescriptor.lodMinClamp = 2000.0;
        baseDescriptor.lodMaxClamp = 3000.0;
        unsigned baseCreate = attempts;
        RDNA4SamplerState *base = newSamplerState(baseDescriptor);
        require(base->_key.lod_min_clamp == 2000.0f &&
            base->_key.lod_max_clamp == 3000.0f &&
            attempts == baseCreate + 3 &&
            createInfos[baseCreate].mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR &&
            createInfos[baseCreate].minLod == 1000.0f &&
            createInfos[baseCreate].maxLod == 1000.0f &&
            createInfos[baseCreate].minLod <= createInfos[baseCreate].maxLod,
            "base LOD above the backend bound was not clamped consistently");
        VkSampler baseComparison = [base rdna4SamplerComparison:YES error:&error];
        require(baseComparison != VK_NULL_HANDLE && !error &&
            [base rdna4SamplerComparison:YES normalizedCoordinates:YES error:&error] == baseComparison,
            "public comparison LOD bounds mismatch");

        RDNA4SamplerState *overrideBase = newSamplerState(bindingDescriptor());
        unsigned overrideBefore = attempts;
        RDNA4SamplerBinding *override = [overrideBase
            rdna4BindingWithLODMinClamp:2000.0f lodMaxClamp:3000.0f error:&error];
        require(override != nil && error == nil &&
            override->_key.lod_min_clamp == 2000.0f &&
            override->_key.lod_max_clamp == 3000.0f &&
            [override vkSampler] == [base vkSampler] &&
            [override rdna4SamplerComparison:YES error:&error] == baseComparison &&
            attempts == overrideBefore,
            "scalar LOD override did not reuse the identical bounded configuration");
        bindingCases += 2;
        override = nil;
        overrideBase = nil;
        base = nil;
    }
    require(lifetimeCreates == lifetimeDestroys,
        "backend LOD bound test leaked a sampler");
    requireMockAndRegistryEmpty();
}

static void testSetterAtomicUpdates(void) {
    resetMockAndRegistry();
    @autoreleasepool {
        NSError *error = nil;
        RDNA4SamplerState *state = newSamplerState(bindingDescriptor());
        RDNA4SamplerBinding *old = [state rdna4Binding:&error];
        require(old != nil && error == nil, "initial binding for setter test");

        RDNA4BindingStateProbe *probe = [RDNA4BindingStateProbe new];
        RDNA4RenderEncoder *render = newRenderTestEncoder(probe);
        RDNA4StageState *fragment = [render rdna4BindingTestFragmentStage];
        fragment->smp[5] = old;
        unsigned beforeAttempts = attempts;
        [render setFragmentSamplerState:state lodMinClamp:1.0f
            lodMaxClamp:3.0f atIndex:5];
        require(fragment->smp[5] != NULL && fragment->smp[5] != old &&
            bindingHasLODClamps(fragment->smp[5], 1.0f, 3.0f),
            "render fragment setter did not install a LOD variant");
        require(attempts == beforeAttempts + 3 &&
            createInfos[beforeAttempts].minLod == 1.0f &&
            createInfos[beforeAttempts].maxLod == 3.0f &&
            probe->generalRetainCount == 1,
            "render setter backend LOD or retention mismatch");

        beforeAttempts = attempts;
        [render setFragmentSamplerState:state lodMinClamp:2.0f
            lodMaxClamp:4.0f atIndex:5];
        require(fragment->smp[5] != NULL &&
            bindingHasLODClamps(fragment->smp[5], 2.0f, 4.0f) &&
            attempts == beforeAttempts + 3 &&
            createInfos[beforeAttempts].minLod == 2.0f &&
            createInfos[beforeAttempts].maxLod == 4.0f &&
            probe->generalRetainCount == 2,
            "render setter replacement or backend LOD mismatch");

        [render setFragmentSamplerState:nil lodMinClamp:0.0f
            lodMaxClamp:0.0f atIndex:5];
        require(fragment->smp[5] == NULL &&
            probe->generalRetainCount == 2 &&
            [render rdna4BindingTestFragmentMask] == 0u,
            "render nil setter did not clear the slot");

        RDNA4BindingStateProbe *computeProbe = [RDNA4BindingStateProbe new];
        RDNA4ComputeEncoder *compute = newComputeTestEncoder(computeProbe);
        RDNA4StageState *computeStage = [compute rdna4BindingTestStage];
        computeStage->smp[7] = old;
        beforeAttempts = attempts;
        [compute setSamplerState:state lodMinClamp:1.0f
            lodMaxClamp:3.0f atIndex:7];
        require(computeStage->smp[7] != NULL &&
            bindingHasLODClamps(computeStage->smp[7], 1.0f, 3.0f) &&
            attempts == beforeAttempts &&
            computeProbe->generalRetainCount == 1,
            "compute setter cached LOD reuse or retention mismatch");
        setterCases++;
        [compute setSamplerState:nil lodMinClamp:0.0f
            lodMaxClamp:0.0f atIndex:7];
        require(computeStage->smp[7] == NULL &&
            computeProbe->generalRetainCount == 1,
            "compute nil setter did not clear the slot");
        setterCases++;

        compute = nil;
        computeProbe = nil;
        [render rdna4BindingTestCleanup];
        render = nil;
        probe = nil;
        old = nil;
        state = nil;
    }
    require(lifetimeCreates == lifetimeDestroys,
        "setter-test handles were not all destroyed");
    requireMockAndRegistryEmpty();
}

static void runRenderBatchLODChecks(BOOL fragment) {
    RDNA4BindingStateProbe *probe = [RDNA4BindingStateProbe new];
    RDNA4RenderEncoder *render = newRenderTestEncoder(probe);
    RDNA4StageState *stage = fragment
        ? [render rdna4BindingTestFragmentStage]
        : [render rdna4BindingTestVertexStage];
    RDNA4SamplerState *state = newSamplerState(bindingDescriptor());

    id __unsafe_unretained samplers[3] = {state, state, state};
    float mins[3] = {1.0f, 2.0f, 3.0f};
    float maxs[3] = {3.0f, 4.0f, 5.0f};
    NSRange range = NSMakeRange(4, 3);
    unsigned batchCreate = attempts;
    if (fragment)
        [render setFragmentSamplerStates:samplers lodMinClamps:mins
            lodMaxClamps:maxs withRange:range];
    else
        [render setVertexSamplerStates:samplers lodMinClamps:mins
            lodMaxClamps:maxs withRange:range];
    require(stage->smp[4] && stage->smp[5] && stage->smp[6] &&
        bindingHasLODClamps(stage->smp[4], 1.0f, 3.0f) &&
        bindingHasLODClamps(stage->smp[5], 2.0f, 4.0f) &&
        bindingHasLODClamps(stage->smp[6], 3.0f, 5.0f) &&
        attempts == batchCreate + 9 &&
        createInfos[batchCreate].minLod == 1.0f &&
        createInfos[batchCreate].maxLod == 3.0f &&
        createInfos[batchCreate + 3].minLod == 2.0f &&
        createInfos[batchCreate + 3].maxLod == 4.0f &&
        createInfos[batchCreate + 6].minLod == 3.0f &&
        createInfos[batchCreate + 6].maxLod == 5.0f,
        "render LOD batch did not install all legal clamps");

    unsigned createsAfterFirst = creates;
    for (unsigned replay = 0; replay < 8; ++replay) {
        if (fragment)
            [render setFragmentSamplerStates:samplers lodMinClamps:mins
                lodMaxClamps:maxs withRange:range];
        else
            [render setVertexSamplerStates:samplers lodMinClamps:mins
                lodMaxClamps:maxs withRange:range];
    }
    require(creates == createsAfterFirst,
        "render LOD batch replay unexpectedly created new samplers");
    setterCases++;

    [render rdna4BindingTestCleanup];
    render = nil;
    probe = nil;
    state = nil;
}

static void testBatchLODSetters(void) {
    resetMockAndRegistry();
    @autoreleasepool {
        runRenderBatchLODChecks(NO);
    }
    requireMockAndRegistryEmpty();
    resetMockAndRegistry();
    @autoreleasepool {
        runRenderBatchLODChecks(YES);
    }
    requireMockAndRegistryEmpty();

    resetMockAndRegistry();
    @autoreleasepool {
        RDNA4BindingStateProbe *probe = [RDNA4BindingStateProbe new];
        RDNA4ComputeEncoder *compute = newComputeTestEncoder(probe);
        RDNA4StageState *stage = [compute rdna4BindingTestStage];
        RDNA4SamplerState *state = newSamplerState(bindingDescriptor());

        id __unsafe_unretained samplers[3] = {state, state, state};
        float mins[3] = {1.0f, 2.0f, 3.0f};
        float maxs[3] = {3.0f, 4.0f, 5.0f};
        NSRange range = NSMakeRange(2, 3);
        unsigned batchCreate = attempts;
        [compute setSamplerStates:samplers lodMinClamps:mins
            lodMaxClamps:maxs withRange:range];
        require(stage->smp[2] && stage->smp[3] && stage->smp[4] &&
            bindingHasLODClamps(stage->smp[2], 1.0f, 3.0f) &&
            bindingHasLODClamps(stage->smp[3], 2.0f, 4.0f) &&
            bindingHasLODClamps(stage->smp[4], 3.0f, 5.0f) &&
            attempts == batchCreate + 9 &&
            createInfos[batchCreate].minLod == 1.0f &&
            createInfos[batchCreate].maxLod == 3.0f &&
            createInfos[batchCreate + 3].minLod == 2.0f &&
            createInfos[batchCreate + 3].maxLod == 4.0f &&
            createInfos[batchCreate + 6].minLod == 3.0f &&
            createInfos[batchCreate + 6].maxLod == 5.0f,
            "compute LOD batch did not install all legal clamps");
        setterCases++;

        compute = nil;
        probe = nil;
        state = nil;
    }
    requireMockAndRegistryEmpty();
}

static void testDescriptorMapping(void) {
    static const VkFilter expectedFilter[2] = {
        VK_FILTER_NEAREST, VK_FILTER_LINEAR,
    };
    static const VkSamplerMipmapMode expectedMip[3] = {
        VK_SAMPLER_MIPMAP_MODE_NEAREST,
        VK_SAMPLER_MIPMAP_MODE_NEAREST,
        VK_SAMPLER_MIPMAP_MODE_LINEAR,
    };
    static const VkSamplerAddressMode expectedAddress[6] = {
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
    };

    for (unsigned minFilter = 0; minFilter < 2; ++minFilter)
        for (unsigned magFilter = 0; magFilter < 2; ++magFilter)
            for (unsigned mipFilter = 0; mipFilter < 3; ++mipFilter) {
                resetMockAndRegistry();
                @autoreleasepool {
                    MTLSamplerDescriptor *descriptor = bindingDescriptor();
                    descriptor.minFilter = (MTLSamplerMinMagFilter)minFilter;
                    descriptor.magFilter = (MTLSamplerMinMagFilter)magFilter;
                    descriptor.mipFilter = (MTLSamplerMipFilter)mipFilter;
                    RDNA4SamplerState *state = newSamplerState(descriptor);
                    (void)state;
                    require(createInfos[0].minFilter == expectedFilter[minFilter] &&
                        createInfos[0].magFilter == expectedFilter[magFilter] &&
                        createInfos[0].mipmapMode == expectedMip[mipFilter],
                        "filter or mip mapping");
                    state = nil;
                }
                requireMockAndRegistryEmpty();
                mappingCases++;
            }

    for (unsigned mode = 0; mode < 6; ++mode) {
        resetMockAndRegistry();
        @autoreleasepool {
            RDNA4R.samplerMirrorClamp = (mode == MTLSamplerAddressModeMirrorClampToEdge);
            syncMockCoreDevice();
            MTLSamplerDescriptor *descriptor = bindingDescriptor();
            descriptor.sAddressMode = (MTLSamplerAddressMode)mode;
            descriptor.tAddressMode = (MTLSamplerAddressMode)mode;
            descriptor.rAddressMode = (MTLSamplerAddressMode)mode;
            descriptor.borderColor = MTLSamplerBorderColorOpaqueWhite;
            RDNA4SamplerState *state = newSamplerState(descriptor);
            (void)state;
            require(createInfos[0].addressModeU == expectedAddress[mode] &&
                createInfos[0].addressModeV == expectedAddress[mode] &&
                createInfos[0].addressModeW == expectedAddress[mode],
                "address mode mapping");
            if ((MTLSamplerAddressMode)mode == MTLSamplerAddressModeClampToZero)
                require(createInfos[0].borderColor ==
                    VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE,
                    "ClampToZero must preserve explicit borderColor");
            if ((MTLSamplerAddressMode)mode == MTLSamplerAddressModeClampToBorderColor)
                require(createInfos[0].borderColor ==
                    VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE,
                    "ClampToBorderColor ignored the border color");
            state = nil;
        }
        requireMockAndRegistryEmpty();
        mappingCases++;
    }

    static const VkBorderColor expectedBorder[3] = {
        VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
        VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
        VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE,
    };
    for (unsigned border = 0; border < 3; ++border) {
        resetMockAndRegistry();
        @autoreleasepool {
            MTLSamplerDescriptor *descriptor = bindingDescriptor();
            descriptor.sAddressMode = MTLSamplerAddressModeClampToBorderColor;
            descriptor.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
            descriptor.rAddressMode = MTLSamplerAddressModeClampToBorderColor;
            descriptor.borderColor = (MTLSamplerBorderColor)border;
            RDNA4SamplerState *state = newSamplerState(descriptor);
            (void)state;
            require(createInfos[0].borderColor == expectedBorder[border],
                "border color mapping");
            state = nil;
        }
        requireMockAndRegistryEmpty();
        mappingCases++;
    }

    for (unsigned compare = 0; compare < 8; ++compare) {
        resetMockAndRegistry();
        @autoreleasepool {
            NSError *error = nil;
            MTLSamplerDescriptor *descriptor = bindingDescriptor();
            descriptor.compareFunction = (MTLCompareFunction)compare;
            RDNA4SamplerState *state = newSamplerState(descriptor);
            require(createInfos[0].compareEnable == VK_FALSE,
                "ordinary sampler unexpectedly enabled comparison");
            VkSampler handle = [state rdna4SamplerComparison:YES error:&error];
            require(handle != VK_NULL_HANDLE && error == nil &&
                createInfos[1].compareEnable == VK_TRUE,
                "comparison function mapping");
            state = nil;
        }
        requireMockAndRegistryEmpty();
        mappingCases++;
    }

    static const NSUInteger anisotropyValues[] = {1, 4, 8};
    for (unsigned i = 0; i < sizeof anisotropyValues / sizeof anisotropyValues[0]; ++i) {
        resetMockAndRegistry();
        @autoreleasepool {
            MTLSamplerDescriptor *descriptor = bindingDescriptor();
            descriptor.maxAnisotropy = anisotropyValues[i];
            RDNA4SamplerState *state = newSamplerState(descriptor);
            (void)state;
            require(createInfos[0].maxAnisotropy == (float)anisotropyValues[i] &&
                createInfos[0].anisotropyEnable ==
                    (anisotropyValues[i] > 1 ? VK_TRUE : VK_FALSE),
                "anisotropy mapping");
            state = nil;
        }
        requireMockAndRegistryEmpty();
        mappingCases++;
    }

    resetMockAndRegistry();
    @autoreleasepool {
        NSError *error = nil;
        MTLSamplerDescriptor *pixelDescriptor = bindingDescriptor();
        pixelDescriptor.normalizedCoordinates = NO;
        pixelDescriptor.minFilter = MTLSamplerMinMagFilterNearest;
        pixelDescriptor.magFilter = MTLSamplerMinMagFilterNearest;
        pixelDescriptor.mipFilter = MTLSamplerMipFilterNotMipmapped;
        pixelDescriptor.sAddressMode = MTLSamplerAddressModeClampToEdge;
        pixelDescriptor.tAddressMode = MTLSamplerAddressModeClampToEdge;
        pixelDescriptor.rAddressMode = MTLSamplerAddressModeClampToEdge;
        pixelDescriptor.maxAnisotropy = 1;
        pixelDescriptor.compareFunction = MTLCompareFunctionNever;
        RDNA4SamplerState *pixel = newSamplerState(pixelDescriptor);
        require([pixel rdna4PixelCoordinates] && [pixel vkSampler] != VK_NULL_HANDLE,
            "pixel coordinate state");
        VkSampler normCmp = [pixel rdna4SamplerComparison:YES normalizedCoordinates:YES error:&error];
        require(normCmp != VK_NULL_HANDLE && error == nil,
            "pixel normalized comparison representation");
        mappingCases += 2;
        pixel = nil;
    }
    requireMockAndRegistryEmpty();
}

enum WrappedField {
    WrappedMinFilter,
    WrappedMagFilter,
    WrappedMipFilter,
    WrappedAnisotropy,
    WrappedFieldCount
};

@interface RDNA4RawWrappedSamplerDescriptor : MTLSamplerDescriptor {
@public
    NSUInteger rawMinFilter;
    NSUInteger rawMagFilter;
    NSUInteger rawMipFilter;
    NSUInteger rawMaxAnisotropy;
}
@end

@implementation RDNA4RawWrappedSamplerDescriptor
- (NSString *)label { return @"wrapped-binding-state"; }
- (BOOL)normalizedCoordinates { return YES; }
- (float)lodMinClamp { return 0.25f; }
- (float)lodMaxClamp { return 12.5f; }
- (BOOL)supportArgumentBuffers { return NO; }
- (MTLSamplerMinMagFilter)minFilter { return rawMinFilter; }
- (MTLSamplerMinMagFilter)magFilter { return rawMagFilter; }
- (MTLSamplerMipFilter)mipFilter { return rawMipFilter; }
- (MTLSamplerAddressMode)sAddressMode { return MTLSamplerAddressModeRepeat; }
- (MTLSamplerAddressMode)tAddressMode { return MTLSamplerAddressModeClampToEdge; }
- (MTLSamplerAddressMode)rAddressMode { return MTLSamplerAddressModeMirrorRepeat; }
- (MTLSamplerBorderColor)borderColor { return MTLSamplerBorderColorOpaqueWhite; }
- (MTLCompareFunction)compareFunction { return MTLCompareFunctionLess; }
- (NSUInteger)maxAnisotropy { return rawMaxAnisotropy; }
@end

static void testWrappedDescriptorFields(void) {
    resetMockAndRegistry();
    @autoreleasepool {
        GarnetDevice *device = [GarnetDevice new];
        require(device != nil, "public device facade allocation");
        for (unsigned field = 0; field < WrappedFieldCount; ++field) {
            RDNA4RawWrappedSamplerDescriptor *d = [RDNA4RawWrappedSamplerDescriptor new];
            d->rawMinFilter = (field == WrappedMinFilter) ? 2u : MTLSamplerMinMagFilterLinear;
            d->rawMagFilter = (field == WrappedMagFilter) ? 2u : MTLSamplerMinMagFilterLinear;
            d->rawMipFilter = (field == WrappedMipFilter) ? 3u : MTLSamplerMipFilterLinear;
            d->rawMaxAnisotropy = (field == WrappedAnisotropy) ? 32u : 4u;
            unsigned beforeAttempts = attempts;
            id state = [device newSamplerStateWithDescriptor:d];
            require(state == nil && attempts == beforeAttempts && allocationCount() == 0,
                "invalid wrapped descriptor field was accepted");
            wrappedRejects++;
        }
        device = nil;
    }
    requireMockAndRegistryEmpty();
}

int main(void) {
    @autoreleasepool {
        RDNA4R.ok = YES;
        RDNA4R.dev = (VkDevice)(uintptr_t)0x1234;
        resetMockAndRegistry();

        testVariantStorageRepresentations();
        testBackendLODBounds();
        testSetterAtomicUpdates();
        testBatchLODSetters();
        testDescriptorMapping();
        testWrappedDescriptorFields();
        run_cpu_texture_oracle();

        gm_sampler_mgr_destroy(&RDNA4R.samplerMgr);
        require(biasViolations == 0, "one or more samplers used mipLodBias");
        require(lifetimeCreates == lifetimeDestroys,
            "successful sampler creations and destroys differ");
        printf("SAMPLER_BINDING_STATE_PASS checks=%u binding_cases=%u "
               "setter_cases=%u mapping_cases=%u wrapped_rejects=%u "
               "oracle_cases=%u simulated_vulkan=1 gpu_execution=0\n",
               checks, bindingCases, setterCases, mappingCases,
               wrappedRejects, oracleCases);
    }
    return 0;
}

#else

int main(void) {
    run_cpu_texture_oracle();
    printf("SAMPLER_BINDING_ORACLE_PASS checks=%u oracle_cases=%u\n",
        checks, oracleCases);
    return 0;
}

#endif
