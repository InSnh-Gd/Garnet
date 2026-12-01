#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_va_gva_bridge.h"

struct mock_ctx_obj {
    enum garnet_avd_route route;
    uint32_t width;
    uint32_t height;
    uint32_t bitDepth;
};

struct mock_backend_state {
    struct garnet_gva_probe_state probe;
    uint32_t rendererId;
    bool allowEncode;
    bool probeOk;
    int32_t openRc;
    int32_t createCtxFailAt; /* 1-based index to force create_context failure, 0 = none */
    int32_t submitRc;
    uint32_t queryStatus;

    int openCalls;
    int closeCalls;
    int createCtxCalls;
    int destroyCtxCalls;
    int submitCalls;
    int queryCalls;
    enum garnet_avd_route lastRoute;
    uint32_t lastBitstreamBytes;
    uint64_t nextFence;
};

static struct garnet_gva_probe_state make_valid_probe(void) {
    struct garnet_gva_probe_state st;
    memset(&st, 0, sizeof(st));
    st.os = garnet_gva_parse_os_version("26.7.2");
    st.abiMinor = 15u;
    st.infoFlags = RDNA4G_INFO_VIDEO | RDNA4G_INFO_READY;
    st.budgetFlags = RDNA4G_BUDGET_APP;
    st.resolvedSymbols = GARNET_GVA_SYM_REQUIRED_DECODE;
    st.expectedStructBytes = GARNET_AVD_ACCELERATOR_BYTES;
    st.observedStructBytes = sizeof(struct garnet_avd_accelerator);
    st.bundleVerified = true;
    st.gvaOptIn = true;
    st.vtDisabled = false;
    return st;
}

static void init_mock_state(struct mock_backend_state *m) {
    memset(m, 0, sizeof(*m));
    m->probe = make_valid_probe();
    m->rendererId = GARNET_AVD_RENDERER_ID_AMD;
    m->allowEncode = false;
    m->probeOk = true;
    m->openRc = GARNET_AVD_OK;
    m->submitRc = GARNET_AVD_OK;
    m->queryStatus = GARNET_AVD_CMD_STATUS_COMPLETE;
    m->nextFence = 100ull;
}

static bool mock_probe(void *userCtx,
                       uint32_t service,
                       struct garnet_gva_probe_state *outState,
                       uint32_t *outRendererId,
                       bool *outAllowEncode) {
    (void)service;
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    if (!m->probeOk) return false;
    *outState = m->probe;
    *outRendererId = m->rendererId;
    *outAllowEncode = m->allowEncode;
    return true;
}

static int32_t mock_open_device(void *userCtx, uint32_t service, void **outDev) {
    (void)service;
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    m->openCalls++;
    if (m->openRc != GARNET_AVD_OK) return m->openRc;
    int *dev = (int *)calloc(1, sizeof(int));
    assert(dev != NULL);
    *dev = 42;
    *outDev = dev;
    return GARNET_AVD_OK;
}

static void mock_close_device(void *userCtx, void *dev) {
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    m->closeCalls++;
    free(dev);
}

static int32_t mock_create_context(void *userCtx,
                                   void *dev,
                                   const struct garnet_va_gva_context_desc *desc,
                                   void **outCtx) {
    assert(dev != NULL);
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    m->createCtxCalls++;
    if (m->createCtxFailAt > 0 && m->createCtxCalls == m->createCtxFailAt) {
        return GARNET_AVD_ERR_CONTEXT_FAIL;
    }
    struct mock_ctx_obj *obj = (struct mock_ctx_obj *)calloc(1, sizeof(*obj));
    assert(obj != NULL);
    obj->route = desc->route;
    obj->width = desc->width;
    obj->height = desc->height;
    obj->bitDepth = desc->bitDepth;
    *outCtx = obj;
    return GARNET_AVD_OK;
}

static void mock_destroy_context(void *userCtx, void *dev, void *ctx) {
    assert(dev != NULL);
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    m->destroyCtxCalls++;
    free(ctx);
}

static int32_t mock_submit_command(void *userCtx,
                                   void *dev,
                                   const struct garnet_va_gva_submit_desc *desc,
                                   uint64_t *outFence) {
    assert(dev != NULL);
    assert(desc != NULL);
    assert(desc->backendContext != NULL);
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    m->submitCalls++;
    m->lastRoute = desc->route;
    m->lastBitstreamBytes = desc->bitstreamBytes;
    if (m->submitRc != GARNET_AVD_OK) return m->submitRc;
    *outFence = ++m->nextFence;
    return GARNET_AVD_OK;
}

static int32_t mock_query_fence(void *userCtx,
                                void *dev,
                                uint64_t fence,
                                bool wait,
                                uint32_t *outStatus) {
    assert(dev != NULL);
    assert(fence > 100ull);
    (void)wait;
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    m->queryCalls++;
    *outStatus = m->queryStatus;
    return GARNET_AVD_OK;
}

static struct garnet_va_gva_backend make_mock_backend(struct mock_backend_state *m) {
    struct garnet_va_gva_backend b;
    memset(&b, 0, sizeof(b));
    b.userCtx = m;
    b.probe = mock_probe;
    b.open_device = mock_open_device;
    b.close_device = mock_close_device;
    b.create_context = mock_create_context;
    b.destroy_context = mock_destroy_context;
    b.submit_command = mock_submit_command;
    b.query_fence = mock_query_fence;
    return b;
}

static void test_abi_layouts(void) {
    assert(sizeof(struct garnet_avd_create_input) == 0x28u);
    assert(sizeof(struct garnet_avd_engine_info) == 0x98u);
    assert(sizeof(struct garnet_avd_media_function_cap) == 0x438u);
    assert(sizeof(struct garnet_avd_device_caps_table) == 0x20u);
    assert(sizeof(struct garnet_avd_driver_capability) == 0x128u);
    assert(sizeof(struct garnet_avd_accelerator) == 0x88u);

    assert(offsetof(struct garnet_avd_accelerator, createDataPath) == 0x08u);
    assert(offsetof(struct garnet_avd_accelerator, scheduleCommands) == 0x58u);
    assert(offsetof(struct garnet_avd_accelerator, getDriverParameter) == 0x80u);
    assert(offsetof(struct garnet_avd_driver_capability, capsTable) == 0x08u);
    assert(offsetof(struct garnet_avd_driver_capability, apiVersion) == 0x10u);
    assert(offsetof(struct garnet_avd_driver_capability, driverName) == 0x1cu);
    assert(offsetof(struct garnet_avd_media_function_cap, inputFormat0) == 0x2cu);
    assert(offsetof(struct garnet_avd_media_function_cap, chainedNext) == 0x430u);
}

static void test_route_policy(void) {
    /* H.264 & HEVC decode always routed; VP9/AV1/MPEG2/VC1/JPEG rejected. */
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_H264, false) ==
           GARNET_AVD_ROUTE_H264_DECODE);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_HEVC, false) ==
           GARNET_AVD_ROUTE_HEVC_DECODE);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_VP9, true) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, 0x02000000ull, true) == /* AV1/unknown */
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_MPEG2, true) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_VC1, true) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DECODE, GARNET_AVD_DEC_JPEG, true) ==
           GARNET_AVD_ROUTE_REJECT);

    /* Encode gated strictly behind allowEncode. */
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_ENCODE, GARNET_AVD_ENC_H264_VCE, false) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_ENCODE, GARNET_AVD_ENC_HEVC_MAIN, false) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_ENCODE, GARNET_AVD_ENC_H264_VCE, true) ==
           GARNET_AVD_ROUTE_H264_ENCODE);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_ENCODE, GARNET_AVD_ENC_HEVC_MAIN, true) ==
           GARNET_AVD_ROUTE_HEVC_ENCODE);

    /* NV12 postproc allowed; DRM/stats/unknown domains rejected. */
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_POSTPROC, GARNET_AVD_PP_OUTPUT, false) ==
           GARNET_AVD_ROUTE_NV12_POSTPROC);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DRM, GARNET_AVD_DEC_H264, true) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_STATS, 1ull, true) ==
           GARNET_AVD_ROUTE_REJECT);
}

static void test_fail_closed_guards(void) {
    uint32_t services[2] = { 0x1001u, 0x1002u };
    struct garnet_avd_create_input in;
    memset(&in, 0, sizeof(in));
    in.selectedIndex = 0;
    in.services = services;
    in.serviceMask = 1u;

    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    memset(&cap, 0, sizeof(cap));

    /* Default non-macOS backend without mock must fail closed. */
    garnet_va_gva_set_backend(NULL);
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(accel == NULL);

    /* Argument validation failures. */
    assert(AVD_CreateAVDAccelerator(NULL, &in, &cap) == GARNET_AVD_ERR_INVALID_ARG);
    assert(AVD_CreateAVDAccelerator(&accel, NULL, &cap) == GARNET_AVD_ERR_INVALID_ARG);
    assert(AVD_CreateAVDAccelerator(&accel, &in, NULL) == GARNET_AVD_ERR_INVALID_ARG);

    struct garnet_avd_create_input badIn = in;
    badIn.selectedIndex = -1;
    assert(AVD_CreateAVDAccelerator(&accel, &badIn, &cap) == GARNET_AVD_ERR_INVALID_ARG);
    badIn = in;
    badIn.selectedIndex = 1; /* bit 1 not set in serviceMask */
    assert(AVD_CreateAVDAccelerator(&accel, &badIn, &cap) == GARNET_AVD_ERR_INVALID_ARG);
    uint32_t zeroSvc[1] = { 0u };
    badIn = in;
    badIn.services = zeroSvc;
    assert(AVD_CreateAVDAccelerator(&accel, &badIn, &cap) == GARNET_AVD_ERR_INVALID_ARG);

    /* Every single probe failure condition must refuse creation before open_device. */
    struct mock_backend_state m;
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    /* 1. gvaOptIn == false */
    init_mock_state(&m);
    m.probe.gvaOptIn = false;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(m.openCalls == 0);

    /* 2. vtDisabled == true */
    init_mock_state(&m);
    m.probe.vtDisabled = true;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(m.openCalls == 0);

    /* 3. OS major upgrade drift (27.0) and downgrade (25.9) and unverified minor (26.8) */
    init_mock_state(&m);
    m.probe.os = garnet_gva_parse_os_version("27.0.0");
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    init_mock_state(&m);
    m.probe.os = garnet_gva_parse_os_version("25.9.0");
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    init_mock_state(&m);
    m.probe.os = garnet_gva_parse_os_version("26.8.0");
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(m.openCalls == 0);

    /* 4. Kernel ABI minor < 15 */
    init_mock_state(&m);
    m.probe.abiMinor = 14u;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);

    /* 5. Kernel HUNG / KILL_SWITCH / VT_DENIED / missing VIDEO / missing BUDGET_APP */
    const uint32_t badInfoFlags[] = {
        RDNA4G_INFO_VIDEO | RDNA4G_INFO_HUNG,
        RDNA4G_INFO_VIDEO | RDNA4G_INFO_KILL_SWITCH,
        RDNA4G_INFO_VIDEO | RDNA4G_INFO_VT_DENIED,
        0u,
    };
    for (size_t i = 0; i < sizeof(badInfoFlags) / sizeof(badInfoFlags[0]); ++i) {
        init_mock_state(&m);
        m.probe.infoFlags = badInfoFlags[i];
        assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    }
    init_mock_state(&m);
    m.probe.budgetFlags = 0u;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);

    /* 6. Missing symbol, struct-size mismatch, unverified bundle, non-whitelisted rendererID */
    init_mock_state(&m);
    m.probe.resolvedSymbols &= ~GARNET_GVA_SYM_DECODE_FRAME;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);

    init_mock_state(&m);
    m.probe.observedStructBytes = GARNET_AVD_ACCELERATOR_BYTES + 8u;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);

    init_mock_state(&m);
    m.probe.expectedStructBytes = 0x90u;
    m.probe.observedStructBytes = 0x90u;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);

    init_mock_state(&m);
    m.probe.bundleVerified = false;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);

    init_mock_state(&m);
    m.rendererId = 0x12345678u;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(m.openCalls == 0);

    garnet_va_gva_set_backend(NULL);
}

static void test_mock_session_lifecycle(void) {
    struct mock_backend_state m;
    init_mock_state(&m);
    m.allowEncode = true;
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x2001u };
    struct garnet_avd_create_input in;
    memset(&in, 0, sizeof(in));
    in.selectedIndex = 0;
    in.services = services;
    in.serviceMask = 1u;

    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    memset(&cap, 0, sizeof(cap));

    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);
    assert(accel != NULL);
    assert(m.openCalls == 1);
    assert(cap.rendererID == GARNET_AVD_RENDERER_ID_AMD);
    assert(cap.apiVersion == GARNET_AVD_API_VERSION);
    assert(strcmp(cap.driverName, GARNET_AVD_DRIVER_NAME) == 0);
    assert(cap.capsTable != NULL);
    assert(cap.capsTable->engineCount == 1u);
    assert(cap.capsTable->functionCount == 5u); /* pp + h264 dec + hevc dec + h264 enc + hevc enc */
    assert(cap.capsTable->functions[1]->chainedNext == cap.capsTable->functions[0]);
    assert(cap.capsTable->functions[2]->chainedNext == cap.capsTable->functions[0]);

    /* CreateDataPath */
    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .flags = 0u, .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);
    assert(dp != NULL);

    /* GetSurfaceAlignment: NV12 succeeds with 256 B stride & 16 px height alignment; non-NV12 fails. */
    uint32_t outW[2] = {0}, outH[2] = {0}, outS[2] = {0}, outA[2] = {0};
    struct garnet_avd_surface_alignment alignIo;
    memset(&alignIo, 0, sizeof(alignIo));
    alignIo.domain = GARNET_AVD_DOMAIN_DECODE;
    alignIo.functionBit = (uint32_t)GARNET_AVD_DEC_H264;
    alignIo.width = 1920u;
    alignIo.height = 1080u;
    alignIo.pixelFormat = GARNET_AVD_FOURCC_NV12;
    alignIo.planeCount = 2u;
    alignIo.outWidths = outW;
    alignIo.outHeights = outH;
    alignIo.outStrides = outS;
    alignIo.outAligns = outA;
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_OK);
    assert(outW[0] == 1920u && outH[0] == 1088u && outS[0] == 2048u && outA[0] == 256u);
    assert(outW[1] == 960u && outH[1] == 544u && outS[1] == 2048u && outA[1] == 256u);

    alignIo.pixelFormat = GARNET_AVD_FOURCC_2VUY;
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_ERR_BAD_FORMAT);
    alignIo.pixelFormat = GARNET_AVD_FOURCC_NV12;
    alignIo.functionBit = (uint32_t)GARNET_AVD_DEC_VP9;
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_ERR_UNSUPPORTED);

    /* Buffer pool info + allocate/free bounds. */
    struct garnet_avd_buffer_pool_info poolInfo;
    memset(&poolInfo, 0, sizeof(poolInfo));
    poolInfo.domain = GARNET_AVD_DOMAIN_DECODE;
    assert(accel->getBufferPoolInfo(dp, &poolInfo) == GARNET_AVD_OK);
    assert(poolInfo.maxBuffers == GARNET_AVD_POOL_MAX_BUFFERS);
    poolInfo.subMode = 1u;
    assert(accel->getBufferPoolInfo(dp, &poolInfo) == GARNET_AVD_ERR_UNSUPPORTED);

    void *bufPtrs[4] = {0};
    struct garnet_avd_buffer_pool_alloc poolAlloc;
    memset(&poolAlloc, 0, sizeof(poolAlloc));
    poolAlloc.poolType = GARNET_AVD_BUFPOOL_PRIMARY;
    poolAlloc.bufferSize = 4096u;
    poolAlloc.bufferCount = 0u;
    poolAlloc.outBufferPtrs = bufPtrs;
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_ERR_INVALID_ARG);
    poolAlloc.bufferCount = 33u;
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_ERR_INVALID_ARG);
    poolAlloc.poolType = 99u;
    poolAlloc.bufferCount = 2u;
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_ERR_INVALID_ARG);

    poolAlloc.poolType = GARNET_AVD_BUFPOOL_PRIMARY;
    poolAlloc.bufferCount = 2u;
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_OK);
    assert(bufPtrs[0] != NULL && bufPtrs[1] != NULL);

    /* Surface pool allocate/free. */
    uint8_t dummySurfs[0x38 * 2];
    memset(dummySurfs, 0, sizeof(dummySurfs));
    struct garnet_avd_surface_pool_alloc surfAlloc = {
        .poolType = GARNET_AVD_SURFPOOL_MAIN,
        .width = 1920u,
        .height = 1080u,
        .surfaceCount = 2u,
        .entries = dummySurfs,
    };
    assert(accel->allocateSurfacePool(dp, &surfAlloc) == GARNET_AVD_OK);
    assert(accel->freeSurfacePool(dp, GARNET_AVD_SURFPOOL_MAIN) == GARNET_AVD_OK);

    /* Mixed batch (valid H.264 + rejected VP9) must roll back with 0 leaked backend contexts! */
    struct garnet_avd_context_config h264Cfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 8u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    struct garnet_avd_context_config vp9Cfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_VP9,
        .width = 1920u,
        .height = 1080u,
    };
    const struct garnet_avd_context_config *mixedItems[2] = { &h264Cfg, &vp9Cfg };
    void *mixedHandles[2] = { (void *)0x1, (void *)0x2 };
    struct garnet_avd_context_config_array mixedArr = {
        .count = 2u,
        .items = mixedItems,
        .outHandles = mixedHandles,
    };
    struct garnet_avd_create_contexts_io mixedIo = { .configs = &mixedArr };
    assert(accel->createMediaContexts(dp, &mixedIo) == GARNET_AVD_ERR_CONTEXT_FAIL);
    assert(mixedHandles[0] == NULL && mixedHandles[1] == NULL);
    assert(mixedIo.outCapsTable == NULL);
    assert(m.createCtxCalls == 1 && m.destroyCtxCalls == 1);

    /* Valid H.264 + HEVC decode contexts succeed. */
    struct garnet_avd_context_config hevcCfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .param0 = 10u,
        .width = 3840u,
        .height = 2160u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *validItems[2] = { &h264Cfg, &hevcCfg };
    void *ctxHandles[2] = {0};
    struct garnet_avd_context_config_array validArr = {
        .count = 2u,
        .items = validItems,
        .outHandles = ctxHandles,
    };
    struct garnet_avd_create_contexts_io validIo = { .configs = &validArr };
    assert(accel->createMediaContexts(dp, &validIo) == GARNET_AVD_OK);
    assert(ctxHandles[0] != NULL && ctxHandles[1] != NULL);
    assert(validIo.outCapsTable == cap.capsTable);

    /* Parameter queries (slots 13..16). */
    uint32_t capOut[7] = {0};
    struct garnet_avd_function_param fparam = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = ctxHandles[1],
        .paramTag = GARNET_AVD_FPARAM_CAPS,
        .paramData = capOut,
    };
    struct garnet_avd_function_param_list fplist = { .count = 1u, .items = &fparam };
    assert(accel->setFunctionParameter(dp, &fplist) == GARNET_AVD_OK);
    assert(accel->getFunctionParameter(dp, &fplist) == GARNET_AVD_OK);
    assert(capOut[2] == 4096u && capOut[4] == 10u);

    struct garnet_avd_driver_param dparam = { .tag = GARNET_AVD_DPARAM_CAPS_TABLE, .value = NULL };
    struct garnet_avd_driver_param_list dplist = { .count = 1u, .items = &dparam };
    assert(accel->getDriverParameter(dp, &dplist) == GARNET_AVD_OK);
    assert(dparam.value == cap.capsTable);

    dparam.tag = GARNET_AVD_DPARAM_DECODE_INFO;
    assert(accel->getDriverParameter(dp, &dplist) == GARNET_AVD_ERR_UNSUPPORTED);

    struct garnet_avd_driver_param setDp = { .tag = 7u, .value = NULL };
    struct garnet_avd_driver_param_list setDplist = { .count = 1u, .items = &setDp };
    assert(accel->setDriverParameter(dp, &setDplist) == GARNET_AVD_OK);
    setDp.tag = 42u;
    assert(accel->setDriverParameter(dp, &setDplist) == GARNET_AVD_ERR_UNSUPPORTED);

    /* ScheduleCommands: mismatched counts & disallowed routes fail before submission. */
    struct garnet_avd_command h264Cmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = ctxHandles[0],
    };
    struct garnet_avd_command badRouteCmd = {
        .domain = GARNET_AVD_DOMAIN_DRM,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = ctxHandles[0],
    };
    const struct garnet_avd_command *badBatch[2] = { &h264Cmd, &badRouteCmd };
    void *tokOut[2] = {0};
    struct garnet_avd_command_list cmdList = { .count = 2u, .items = badBatch };
    struct garnet_avd_command_token_list tokList = { .count = 1u, .tokens = tokOut };
    assert(accel->scheduleCommands(dp, &cmdList, &tokList) == GARNET_AVD_ERR_INVALID_ARG);
    tokList.count = 2u;
    assert(accel->scheduleCommands(dp, &cmdList, &tokList) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(m.submitCalls == 0); /* Entire batch rejected before any submit! */

    /* Valid H.264 + HEVC decode batch dispatches and completes cleanly. */
    struct garnet_avd_command hevcCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = ctxHandles[1],
    };
    const struct garnet_avd_command *goodBatch[2] = { &h264Cmd, &hevcCmd };
    cmdList.items = goodBatch;
    assert(accel->scheduleCommands(dp, &cmdList, &tokList) == GARNET_AVD_OK);
    assert(m.submitCalls == 2);
    assert(m.lastRoute == GARNET_AVD_ROUTE_HEVC_DECODE);
    assert(m.lastBitstreamBytes == 4096u);
    assert(tokOut[0] != NULL && tokOut[1] != NULL);

    struct garnet_avd_command_query queries[2] = {
        { .token = tokOut[0], .waitMode = 1u },
        { .token = tokOut[1], .waitMode = 1u },
    };
    struct garnet_avd_command_query_list qlist = { .count = 2u, .items = queries };
    assert(accel->queryCommandCompletion(dp, &qlist) == GARNET_AVD_OK);
    assert(queries[0].outStatus == GARNET_AVD_CMD_STATUS_COMPLETE && queries[0].outDetail == 0u);
    assert(queries[1].outStatus == GARNET_AVD_CMD_STATUS_COMPLETE && queries[1].outDetail == 0u);
    /* Re-querying a retired token must fail closed. */
    assert(accel->queryCommandCompletion(dp, &qlist) == GARNET_AVD_ERR_INVALID_ARG);

    /* Clean teardown: zero leaked buffers, contexts, or backend device handles. */
    assert(accel->freeBufferPool(dp, GARNET_AVD_BUFPOOL_PRIMARY) == GARNET_AVD_OK);
    struct garnet_avd_delete_contexts_in delIn = { .count = 2u, .handles = ctxHandles };
    assert(accel->deleteMediaContexts(dp, &delIn) == GARNET_AVD_OK);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);

    assert(m.openCalls == 1 && m.closeCalls == 1);
    assert(m.createCtxCalls == m.destroyCtxCalls);

    /* Decode-only mode omits encode caps, rolls back backend create_context error, and cleans up on destroyDataPath. */
    init_mock_state(&m);
    m.allowEncode = false;
    accel = NULL;
    memset(&cap, 0, sizeof(cap));
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);
    assert(cap.capsTable->functionCount == 3u);
    dp = NULL;
    dpIn.accelerator = accel;
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    m.createCtxFailAt = 2;
    assert(accel->createMediaContexts(dp, &validIo) == GARNET_AVD_ERR_CONTEXT_FAIL);
    assert(m.createCtxCalls == 2 && m.destroyCtxCalls == 1); /* 1st created ctx rolled back */

    m.createCtxFailAt = 0;
    assert(accel->createMediaContexts(dp, &validIo) == GARNET_AVD_OK);
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_OK);
    /* Destroy data path without explicitly deleting contexts or freeing pools: ASan/LSan verifies zero leaks. */
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 1);
    assert(m.createCtxCalls == 4 && m.destroyCtxCalls == 3);
    garnet_va_gva_set_backend(NULL);
}

int main(void) {
    test_abi_layouts();
    test_route_policy();
    test_fail_closed_guards();
    test_mock_session_lifecycle();
    puts("PASS test-va-gva");
    return 0;
}
