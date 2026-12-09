#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_va_gva_bridge.h"
#include "garnet_va_gva_parameters.h"
#include "garnet_vcn5_native.h"
#include "garnet_vt_h264.h"
#include "garnet_vt_h265.h"
#include "amd/garnet_vcn_queue_pure.h"

struct mock_ctx_obj {
    enum garnet_avd_route route;
    uint32_t width;
    uint32_t height;
    uint32_t bitDepth;
};

struct mock_backend_state {
    pthread_mutex_t lock;
    struct garnet_gva_probe_state probe;
    uint32_t rendererId;
    bool allowEncode;
    bool probeOk;
    bool verifyTaggedPayload;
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
    const void *lastBitstreamData;
    uint32_t lastBitstreamOffset;
    uint32_t lastBitstreamBytes;
    uint32_t lastPoolType;
    uint32_t lastPoolIndex;
    bool lastHasPoolRef;
    void *lastOutputSurfaceRef;
    void *lastInputSurfaceRef;
    uint32_t lastTileOffsetX;
    uint32_t lastTileOffsetY;
    uint32_t lastPicWidth;
    uint32_t lastPicHeight;
    uint32_t lastSliceCount;
    uint32_t lastSliceOffsets[4];
    uint8_t *lastEncodeOutData;
    uint32_t lastEncodeOutCapacity;
    uint32_t *lastEncodeOutBytesDst;
    uint32_t *lastEncodeFeedbackBitsDst;
    uint64_t nextFence;
};

static struct garnet_gva_probe_state make_valid_probe(void) {
    struct garnet_gva_probe_state st;
    memset(&st, 0, sizeof(st));
    st.os = garnet_gva_parse_os_version("26.7.2");
    st.abiMinor = 15u;
    st.infoFlags = GM_GRNT_INFO_FLAG_VIDEO | GM_GRNT_INFO_FLAG_READY;
    st.budgetFlags = GARNET_VT_BUDGET_APP;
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
    pthread_mutex_init(&m->lock, NULL);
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
    pthread_mutex_lock(&m->lock);
    m->openCalls++;
    int32_t rc = m->openRc;
    pthread_mutex_unlock(&m->lock);
    if (rc != GARNET_AVD_OK) return rc;
    int *dev = (int *)calloc(1, sizeof(int));
    assert(dev != NULL);
    *dev = 42;
    *outDev = dev;
    return GARNET_AVD_OK;
}

static void mock_close_device(void *userCtx, void *dev) {
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    pthread_mutex_lock(&m->lock);
    m->closeCalls++;
    pthread_mutex_unlock(&m->lock);
    free(dev);
}

static int32_t mock_create_context(void *userCtx,
                                   void *dev,
                                   const struct garnet_va_gva_context_desc *desc,
                                   void **outCtx) {
    assert(dev != NULL);
    struct mock_backend_state *m = (struct mock_backend_state *)userCtx;
    pthread_mutex_lock(&m->lock);
    m->createCtxCalls++;
    bool fail = (m->createCtxFailAt > 0 && m->createCtxCalls == m->createCtxFailAt);
    pthread_mutex_unlock(&m->lock);
    if (fail) {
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
    pthread_mutex_lock(&m->lock);
    m->destroyCtxCalls++;
    pthread_mutex_unlock(&m->lock);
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
    pthread_mutex_lock(&m->lock);
    m->submitCalls++;
    m->lastRoute = desc->route;
    m->lastBitstreamData = desc->bitstreamData;
    m->lastBitstreamOffset = desc->bitstreamOffset;
    m->lastBitstreamBytes = desc->bitstreamBytes;
    m->lastPoolType = desc->poolType;
    m->lastPoolIndex = desc->poolIndex;
    m->lastHasPoolRef = desc->hasPoolRef;
    m->lastOutputSurfaceRef = desc->outputSurfaceRef;
    m->lastInputSurfaceRef = desc->inputSurfaceRef;
    m->lastTileOffsetX = desc->tileOffsetX;
    m->lastTileOffsetY = desc->tileOffsetY;
    m->lastPicWidth = desc->picWidth;
    m->lastPicHeight = desc->picHeight;
    m->lastSliceCount = desc->sliceCount;
    for (uint32_t s = 0u; s < 4u; ++s) {
        m->lastSliceOffsets[s] = (s < desc->sliceCount) ? desc->sliceOffsets[s] : 0u;
    }
    m->lastEncodeOutData = desc->encodeOutData;
    m->lastEncodeOutCapacity = desc->encodeOutCapacity;
    m->lastEncodeOutBytesDst = desc->encodeOutBytesDst;
    m->lastEncodeFeedbackBitsDst = desc->encodeFeedbackBitsDst;
    const bool verifyPayload = m->verifyTaggedPayload;
    const int32_t submitRc = m->submitRc;
    uint64_t fence = 0ull;
    if (submitRc == GARNET_AVD_OK) {
        fence = ++m->nextFence;
    }
    pthread_mutex_unlock(&m->lock);

    if (verifyPayload) {
        const struct mock_ctx_obj *ctx = (const struct mock_ctx_obj *)desc->backendContext;
        const uint8_t expectedByte = (uint8_t)(0x30u + ((ctx->width - 1024u) / 16u));
        assert(desc->hasPoolRef);
        assert(desc->bitstreamData != NULL);
        assert(desc->bitstreamBytes == 512u);
        const uint8_t *bytes = (const uint8_t *)desc->bitstreamData;
        for (uint32_t i = 0u; i < desc->bitstreamBytes; ++i) {
            assert(bytes[i] == expectedByte);
        }
    }
    if (submitRc != GARNET_AVD_OK) return submitRc;
    *outFence = fence;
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
    pthread_mutex_lock(&m->lock);
    m->queryCalls++;
    *outStatus = m->queryStatus;
    pthread_mutex_unlock(&m->lock);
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

struct test_h264_slice_entry {
    uint32_t sliceBytes;
    uint32_t sliceOffset;
};

struct test_h264_dec_fixture {
    uint8_t params[0x2b8];
    struct test_h264_slice_entry slices[4];
    const struct test_h264_slice_entry *slicePtrs[4];
};

static void init_h264_dec_fixture(struct test_h264_dec_fixture *f,
                                  uint32_t poolType,
                                  uint32_t poolIndex,
                                  uint32_t sliceOffset,
                                  uint32_t sliceBytes) {
    memset(f, 0, sizeof(*f));
    f->slices[0].sliceBytes = sliceBytes;
    f->slices[0].sliceOffset = sliceOffset;
    f->slicePtrs[0] = &f->slices[0];
    uint32_t sliceCount = 1u;
    const void *ptrsAddr = f->slicePtrs;
    memcpy(f->params + GARNET_AVD_H264_DEC_POOL_TYPE_OFF, &poolType, sizeof(poolType));
    memcpy(f->params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &poolIndex, sizeof(poolIndex));
    memcpy(f->params + GARNET_AVD_H264_DEC_SLICE_COUNT_OFF, &sliceCount, sizeof(sliceCount));
    memcpy(f->params + GARNET_AVD_H264_DEC_SLICE_PTRS_OFF, &ptrsAddr, sizeof(ptrsAddr));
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
    assert(offsetof(struct garnet_avd_media_function_cap, inputs) == 0x2cu);
    assert(offsetof(struct garnet_avd_media_function_cap, outputFormatCount) == 0x22cu);
    assert(offsetof(struct garnet_avd_media_function_cap, outputs) == 0x230u);
    assert(offsetof(struct garnet_avd_media_function_cap, chainedNext) == 0x430u);
    assert(sizeof(struct garnet_avd_buffer_pool_info) == 0x34u);
    assert(offsetof(struct garnet_avd_buffer_pool_info, minBuffers) == 0x1cu);
    assert(offsetof(struct garnet_avd_buffer_pool_info, alignment) == 0x30u);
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

    /* Encode (domain=0x20, H.264=0x800, HEVC=0x1000) gated strictly behind allowEncode. */
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_ENCODE, GARNET_AVD_ENC_H264, false) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_ENCODE, GARNET_AVD_ENC_HEVC, false) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_ENCODE, GARNET_AVD_ENC_H264, true) ==
           GARNET_AVD_ROUTE_H264_ENCODE);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_ENCODE, GARNET_AVD_ENC_HEVC, true) ==
           GARNET_AVD_ROUTE_HEVC_ENCODE);
    /* Legacy swapped domain=0x02 encode bitmasks must be rejected. */
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_GFX_POSTPROC, 0x20ull, true) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_GFX_POSTPROC, 0x40000000ull, true) ==
           GARNET_AVD_ROUTE_REJECT);

    /* Postproc (0x10/1, 0x10/0x20) and graphics engine postproc (0x02/0x10) allowed. */
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_POSTPROC, GARNET_AVD_PP_OUTPUT, false) ==
           GARNET_AVD_ROUTE_NV12_POSTPROC);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_GFX_POSTPROC, GARNET_AVD_GFX_PP_CONVERT, false) ==
           GARNET_AVD_ROUTE_NV12_POSTPROC);

    /* Domain 0x80 is ALWAYS rejected for command routing; clear 0x80/1 -> decode allowed only in context discovery. */
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_CHAIN, GARNET_AVD_CHAIN_CLEAR, true) ==
           GARNET_AVD_ROUTE_REJECT);
    assert(garnet_avd_classify_route(GARNET_AVD_DOMAIN_DRM, GARNET_AVD_DEC_H264, true) ==
           GARNET_AVD_ROUTE_REJECT);

    struct garnet_avd_context_config decH264 = {
        .domain = GARNET_AVD_DOMAIN_DECODE, .functionBit = GARNET_AVD_DEC_H264,
    };
    struct garnet_avd_context_config decHevc = {
        .domain = GARNET_AVD_DOMAIN_DECODE, .functionBit = GARNET_AVD_DEC_HEVC,
    };
    struct garnet_avd_context_config decVp9 = {
        .domain = GARNET_AVD_DOMAIN_DECODE, .functionBit = GARNET_AVD_DEC_VP9,
    };
    struct garnet_avd_context_config clearChain = {
        .domain = GARNET_AVD_DOMAIN_CHAIN,
        .functionBit = GARNET_AVD_CHAIN_CLEAR,
        .param1 = 0u,
        .chainedNext = &decH264,
    };
    assert(garnet_avd_classify_context(&clearChain, false) == GARNET_AVD_ROUTE_CLEAR_CHAIN);
    clearChain.chainedNext = &decHevc;
    assert(garnet_avd_classify_context(&clearChain, false) == GARNET_AVD_ROUTE_CLEAR_CHAIN);
    /* Clear chains allow non-zero bandwidth weight in param1; DRM subtypes / non-decode fail closed. */
    clearChain.chainedNext = &decVp9;
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_REJECT);
    clearChain.chainedNext = NULL;
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_REJECT);
    clearChain.chainedNext = &decH264;
    clearChain.param1 = 0x59a6000u;
    decH264.param1 = 0x59a6000u;
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_CLEAR_CHAIN);
    clearChain.functionBit = 2ull; /* DRM subtype != CLEAR */
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_REJECT);
    clearChain.functionBit = GARNET_AVD_CHAIN_CLEAR;
    struct garnet_avd_context_config nested = {
        .domain = GARNET_AVD_DOMAIN_DECODE, .functionBit = GARNET_AVD_DEC_H264,
    };
    decH264.chainedNext = &nested; /* nested chain rejected */
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_REJECT);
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
        GM_GRNT_INFO_FLAG_VIDEO | GM_GRNT_INFO_FLAG_HUNG,
        GM_GRNT_INFO_FLAG_VIDEO | GARNET_VT_INFO_FLAG_KILL_SWITCH,
        GM_GRNT_INFO_FLAG_VIDEO | GARNET_VT_INFO_FLAG_VT_DENIED,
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
    assert(m.openCalls == 0);
    assert(cap.rendererID == GARNET_AVD_RENDERER_ID_AMD);
    assert(cap.apiVersion == GARNET_AVD_API_VERSION);
    assert(strcmp(cap.driverName, GARNET_AVD_DRIVER_NAME) == 0);
    assert(cap.capsTable != NULL);
    /* Engines: vcn0 engine (id=4) + graphics engine (id=1). */
    assert(cap.capsTable->engineCount == 2u);
    assert(cap.capsTable->engines[0]->engineId == 4u &&
           strcmp(cap.capsTable->engines[0]->name, "vcn0 engine") == 0);
    assert(cap.capsTable->engines[1]->engineId == 1u &&
           strcmp(cap.capsTable->engines[1]->name, "graphics engine") == 0 &&
           cap.capsTable->engines[1]->bandwidth == 0x500000000ull);

    /* Functions: pp + gfxPp(0x02/0x10) + h264 dec + hevc dec + 2x 0x80/1 chains + h264/hevc enc (0x20). */
    assert(cap.capsTable->functionCount == 8u);
    assert(cap.capsTable->functions[1]->domain == GARNET_AVD_DOMAIN_GFX_POSTPROC &&
           cap.capsTable->functions[1]->functionBit == GARNET_AVD_GFX_PP_CONVERT &&
           cap.capsTable->functions[1]->engineId == 1u &&
           cap.capsTable->functions[1]->outputFormatCount == 1u &&
           cap.capsTable->functions[1]->outputs[0].fourcc == GARNET_AVD_FOURCC_NV12);
    assert(cap.capsTable->functions[2]->domain == GARNET_AVD_DOMAIN_DECODE &&
           cap.capsTable->functions[2]->functionBit == GARNET_AVD_DEC_H264 &&
           cap.capsTable->functions[2]->chainedNext == cap.capsTable->functions[0] &&
           cap.capsTable->functions[2]->outputFormatCount == 1u &&
           cap.capsTable->functions[2]->outputs[0].fourcc == GARNET_AVD_FOURCC_NV12);
    assert(cap.capsTable->functions[3]->domain == GARNET_AVD_DOMAIN_DECODE &&
           cap.capsTable->functions[3]->functionBit == GARNET_AVD_DEC_HEVC &&
           cap.capsTable->functions[3]->chainedNext == NULL &&
           cap.capsTable->functions[3]->outputFormatCount == 4u &&
           cap.capsTable->functions[3]->outputs[0].fourcc == GARNET_AVD_FOURCC_NV12 &&
           cap.capsTable->functions[3]->outputs[1].fourcc == GARNET_AVD_FOURCC_X420 &&
           cap.capsTable->functions[3]->outputs[2].fourcc == GARNET_AVD_FOURCC_420F &&
           cap.capsTable->functions[3]->outputs[3].fourcc == GARNET_AVD_FOURCC_XF20);
    assert(cap.capsTable->functions[4]->domain == GARNET_AVD_DOMAIN_CHAIN &&
           cap.capsTable->functions[4]->functionBit == GARNET_AVD_CHAIN_CLEAR &&
           cap.capsTable->functions[4]->inputs[0].fourcc == GARNET_AVD_FOURCC_RAWB &&
           cap.capsTable->functions[4]->outputs[0].fourcc == GARNET_AVD_FOURCC_RAWB &&
           cap.capsTable->functions[4]->chainedNext == cap.capsTable->functions[2]);
    assert(cap.capsTable->functions[5]->domain == GARNET_AVD_DOMAIN_CHAIN &&
           cap.capsTable->functions[5]->functionBit == GARNET_AVD_CHAIN_CLEAR &&
           cap.capsTable->functions[5]->chainedNext == cap.capsTable->functions[3]);
    assert(cap.capsTable->functions[6]->domain == GARNET_AVD_DOMAIN_ENCODE &&
           cap.capsTable->functions[6]->functionBit == GARNET_AVD_ENC_H264 &&
           cap.capsTable->functions[6]->inputs[0].fourcc == GARNET_AVD_FOURCC_NV12 &&
           cap.capsTable->functions[6]->outputs[0].fourcc == GARNET_AVD_FOURCC_RAWB);
    assert(cap.capsTable->functions[7]->domain == GARNET_AVD_DOMAIN_ENCODE &&
           cap.capsTable->functions[7]->functionBit == GARNET_AVD_ENC_HEVC &&
           cap.capsTable->functions[7]->outputs[0].fourcc == GARNET_AVD_FOURCC_RAWB);

    /* CreateDataPath */
    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .flags = 0u, .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);
    assert(dp != NULL);

    /* GetSurfaceAlignment: NV12/420f (8-bit) and x420/xf20 (10-bit) succeed; 2vuy fails. */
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

    alignIo.pixelFormat = GARNET_AVD_FOURCC_X420;
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_OK);
    assert(outS[0] == 3840u && outS[1] == 3840u);

    alignIo.pixelFormat = GARNET_AVD_FOURCC_2VUY;
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_ERR_BAD_FORMAT);
    alignIo.pixelFormat = GARNET_AVD_FOURCC_NV12;
    alignIo.functionBit = (uint32_t)GARNET_AVD_DEC_VP9;
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_ERR_UNSUPPORTED);

    /* Buffer pool info: {0x40, 0x80, 0, 0, 0, 0x80} for decode/pp/chain; {8, 8, 0, 0, 0, 0} for encode; subMode==1 fails. */
    const uint32_t okDomains[] = {
        GARNET_AVD_DOMAIN_DECODE,
        GARNET_AVD_DOMAIN_GFX_POSTPROC,
        GARNET_AVD_DOMAIN_POSTPROC,
        GARNET_AVD_DOMAIN_ENCODE,
        GARNET_AVD_DOMAIN_CHAIN,
    };
    for (size_t d = 0; d < sizeof(okDomains) / sizeof(okDomains[0]); ++d) {
        struct garnet_avd_buffer_pool_info poolInfo;
        memset(&poolInfo, 0xAA, sizeof(poolInfo));
        poolInfo.domain = okDomains[d];
        poolInfo.subMode = 0u;
        assert(accel->getBufferPoolInfo(dp, &poolInfo) == GARNET_AVD_OK);
        if (okDomains[d] == GARNET_AVD_DOMAIN_ENCODE) {
            assert(poolInfo.minBuffers == 8u && poolInfo.maxBuffers == 8u &&
                   poolInfo.reserved2[0] == 0u && poolInfo.reserved2[1] == 0u &&
                   poolInfo.maxBufferBytes == 0u && poolInfo.alignment == 0u);
        } else {
            assert(poolInfo.minBuffers == 0x40u && poolInfo.maxBuffers == 0x80u &&
                   poolInfo.reserved2[0] == 0u && poolInfo.reserved2[1] == 0u &&
                   poolInfo.maxBufferBytes == 0u && poolInfo.alignment == 0x80u);
        }
        poolInfo.subMode = 1u;
        assert(accel->getBufferPoolInfo(dp, &poolInfo) == GARNET_AVD_ERR_UNSUPPORTED);
    }

    void *priBufPtrs[4] = {0};
    struct garnet_avd_buffer_pool_alloc poolAlloc;
    memset(&poolAlloc, 0, sizeof(poolAlloc));
    poolAlloc.poolType = GARNET_AVD_BUFPOOL_PRIMARY;
    poolAlloc.bufferSize = 4096u;
    poolAlloc.bufferCount = 0u;
    poolAlloc.outBufferPtrs = priBufPtrs;
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_ERR_INVALID_ARG);
    poolAlloc.bufferCount = 33u;
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_ERR_INVALID_ARG);
    poolAlloc.poolType = 99u;
    poolAlloc.bufferCount = 2u;
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_ERR_INVALID_ARG);

    poolAlloc.poolType = GARNET_AVD_BUFPOOL_PRIMARY;
    poolAlloc.bufferCount = 2u;
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_OK);
    assert(priBufPtrs[0] != NULL && priBufPtrs[1] != NULL);

    void *secBufPtrs[3] = {0};
    struct garnet_avd_buffer_pool_alloc secPoolAlloc = {
        .poolType = GARNET_AVD_BUFPOOL_SECONDARY,
        .bufferSize = 8192u,
        .bufferCount = 3u,
        .outBufferPtrs = secBufPtrs,
    };
    assert(accel->allocateBufferPool(dp, &secPoolAlloc) == GARNET_AVD_OK);
    assert(secBufPtrs[0] != NULL && secBufPtrs[1] != NULL && secBufPtrs[2] != NULL);

    /* Surface pool allocate/free: writes CPU pointers into *(void **)(entries[i] + 0x30) and validates slots. */
    uintptr_t surfEntries[7 * 2];
    memset(surfEntries, 0, sizeof(surfEntries));
    void *surfOutPtrs[2] = { NULL, NULL };
    struct garnet_avd_surface_pool_alloc surfAlloc = {
        .poolType = GARNET_AVD_SURFPOOL_MAIN,
        .width = 640u,
        .height = 360u,
        .surfaceCount = 2u,
        .entries = surfEntries,
    };
    /* NULL out-pointer slot at +0x30 must fail closed. */
    assert(accel->allocateSurfacePool(dp, &surfAlloc) == GARNET_AVD_ERR_INVALID_ARG);
    surfEntries[0 * 7 + 6] = (uintptr_t)&surfOutPtrs[0];
    surfEntries[1 * 7 + 6] = (uintptr_t)&surfOutPtrs[1];
    assert(accel->allocateSurfacePool(dp, &surfAlloc) == GARNET_AVD_OK);
    assert(surfOutPtrs[0] != NULL && surfOutPtrs[1] != NULL && surfOutPtrs[0] != surfOutPtrs[1]);
    memset(surfOutPtrs[0], 0x5A, 640u * 360u);
    memset(surfOutPtrs[1], 0xA5, 640u * 360u);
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
    assert(m.openCalls == 0 && m.createCtxCalls == 0 && m.destroyCtxCalls == 0);

    /* Valid H.264 + HEVC decode + clear 0x80/1 chain + H.264 encode contexts succeed. */
    struct garnet_avd_context_config hevcCfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .param0 = 10u,
        .width = 3840u,
        .height = 2160u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    struct garnet_avd_context_config chainCfg = {
        .domain = GARNET_AVD_DOMAIN_CHAIN,
        .functionBit = GARNET_AVD_CHAIN_CLEAR,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_RAWB,
        .chainedNext = &h264Cfg,
    };
    struct garnet_avd_context_config h264EncCfg = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_H264,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_NV12,
        .dstFourCC = GARNET_AVD_FOURCC_RAWB,
    };
    const struct garnet_avd_context_config *validItems[4] = { &h264Cfg, &hevcCfg, &chainCfg, &h264EncCfg };
    void *ctxHandles[4] = {0};
    struct garnet_avd_context_config_array validArr = {
        .count = 4u,
        .items = validItems,
        .outHandles = ctxHandles,
    };
    struct garnet_avd_create_contexts_io validIo = { .configs = &validArr };
    assert(accel->createMediaContexts(dp, &validIo) == GARNET_AVD_OK);
    assert(ctxHandles[0] != NULL && ctxHandles[1] != NULL &&
           ctxHandles[2] != NULL && ctxHandles[3] != NULL);
    assert(validIo.outCapsTable == cap.capsTable);

    /* Parameter queries (slots 13..16): 0x0b tile alignment + 0x0e capsTable (0x02 DRM refused). */
    struct garnet_avd_tile_caps tileOut;
    memset(&tileOut, 0, sizeof(tileOut));
    struct garnet_avd_function_param fparam = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = ctxHandles[1],
        .paramTag = GARNET_AVD_FPARAM_CAPS,
        .paramData = &tileOut,
    };
    struct garnet_avd_function_param_list fplist = { .count = 1u, .items = &fparam };
    assert(accel->setFunctionParameter(dp, &fplist) == GARNET_AVD_OK);
    assert(accel->getFunctionParameter(dp, &fplist) == GARNET_AVD_OK);
    assert(tileOut.tileWidthAlignment == 32u && tileOut.tileHeightAlignment == 2u &&
           tileOut.maxCanvasRowBytes == 4096u && tileOut.minTileWidth == 64u &&
           tileOut.minTileHeight == 64u && tileOut.maxTileWidth == 4096u &&
           tileOut.maxTileHeight == 4320u);

    struct garnet_avd_driver_param dparam = { .tag = GARNET_AVD_DPARAM_CAPS_TABLE, .value = NULL };
    struct garnet_avd_driver_param_list dplist = { .count = 1u, .items = &dparam };
    assert(accel->getDriverParameter(dp, &dplist) == GARNET_AVD_OK);
    assert(dparam.value == cap.capsTable);

    dparam.tag = GARNET_AVD_DPARAM_DRM_STATUS;
    assert(accel->getDriverParameter(dp, &dplist) == GARNET_AVD_ERR_UNSUPPORTED);

    struct garnet_avd_driver_param setDp = { .tag = 7u, .value = NULL };
    struct garnet_avd_driver_param_list setDplist = { .count = 1u, .items = &setDp };
    assert(accel->setDriverParameter(dp, &setDplist) == GARNET_AVD_OK);
    setDp.tag = 42u;
    assert(accel->setDriverParameter(dp, &setDplist) == GARNET_AVD_ERR_UNSUPPORTED);

    /* ScheduleCommands: pool indexing from codecParams, OOB rejection, and 0x80 refusal. */
    struct test_h264_dec_fixture h264Fix;
    init_h264_dec_fixture(&h264Fix, GARNET_AVD_BUFPOOL_SECONDARY, 2u, 0u, 8192u);

    struct garnet_avd_command h264Cmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = ctxHandles[0],
        .codecParams = h264Fix.params,
    };
    struct garnet_avd_command badRouteCmd = {
        .domain = GARNET_AVD_DOMAIN_CHAIN,
        .functionBit = GARNET_AVD_CHAIN_CLEAR,
        .mediaContext = ctxHandles[2],
    };
    const struct garnet_avd_command *badBatch[2] = { &h264Cmd, &badRouteCmd };
    void *tokOut[2] = {0};
    struct garnet_avd_command_list cmdList = { .count = 2u, .items = badBatch };
    struct garnet_avd_command_token_list tokList = { .count = 1u, .tokens = tokOut };
    assert(accel->scheduleCommands(dp, &cmdList, &tokList) == GARNET_AVD_ERR_INVALID_ARG);
    tokList.count = 2u;
    assert(accel->scheduleCommands(dp, &cmdList, &tokList) == GARNET_AVD_ERR_UNSUPPORTED);
    assert(m.submitCalls == 0); /* Entire batch rejected before any submit! */

    /* OOB poolIndex and unallocated poolType must fail closed before submit. */
    uint32_t pType = GARNET_AVD_BUFPOOL_SECONDARY;
    uint32_t pIdx = 3u; /* secondary pool has 3 buffers (0..2) */
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &pIdx, sizeof(pIdx));
    const struct garnet_avd_command *oneH264[1] = { &h264Cmd };
    void *oneTok[1] = {0};
    struct garnet_avd_command_list oneList = { .count = 1u, .items = oneH264 };
    struct garnet_avd_command_token_list oneTokList = { .count = 1u, .tokens = oneTok };
    assert(accel->scheduleCommands(dp, &oneList, &oneTokList) == GARNET_AVD_ERR_INVALID_ARG);
    pType = GARNET_AVD_BUFPOOL_AUX; /* not allocated */
    pIdx = 0u;
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_POOL_TYPE_OFF, &pType, sizeof(pType));
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &pIdx, sizeof(pIdx));
    assert(accel->scheduleCommands(dp, &oneList, &oneTokList) == GARNET_AVD_ERR_INVALID_ARG);
    assert(m.submitCalls == 0);

    /* Valid H.264 decode selects SECONDARY[2] instead of hardcoded PRIMARY[0]. */
    pType = GARNET_AVD_BUFPOOL_SECONDARY;
    pIdx = 2u;
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_POOL_TYPE_OFF, &pType, sizeof(pType));
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &pIdx, sizeof(pIdx));
    assert(accel->scheduleCommands(dp, &oneList, &oneTokList) == GARNET_AVD_OK);
    assert(m.submitCalls == 1 && m.lastRoute == GARNET_AVD_ROUTE_H264_DECODE &&
           m.lastHasPoolRef && m.lastPoolType == GARNET_AVD_BUFPOOL_SECONDARY &&
           m.lastPoolIndex == 2u && m.lastBitstreamData == secBufPtrs[2] &&
           m.lastBitstreamBytes == 8192u && m.lastSliceCount == 1u);
    struct garnet_avd_command_query oneQ = { .token = oneTok[0], .waitMode = 1u };
    struct garnet_avd_command_query_list oneQList = { .count = 1u, .items = &oneQ };
    assert(accel->queryCommandCompletion(dp, &oneQList) == GARNET_AVD_OK);

    /* Valid H.264 encode selects PRIMARY[1] from codecParams +0x00/+0x04. */
    uint8_t encParams[0x340];
    memset(encParams, 0, sizeof(encParams));
    uint32_t encPoolType = GARNET_AVD_BUFPOOL_PRIMARY, encPoolIdx = 1u;
    memcpy(encParams + GARNET_AVD_H264_ENC_POOL_TYPE_OFF, &encPoolType, 4u);
    memcpy(encParams + GARNET_AVD_H264_ENC_POOL_INDEX_OFF, &encPoolIdx, 4u);
    struct garnet_avd_command encCmd = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_H264,
        .mediaContext = ctxHandles[3],
        .codecParams = encParams,
    };
    const struct garnet_avd_command *oneEnc[1] = { &encCmd };
    oneList.items = oneEnc;
    assert(accel->scheduleCommands(dp, &oneList, &oneTokList) == GARNET_AVD_OK);
    assert(m.submitCalls == 2 && m.lastRoute == GARNET_AVD_ROUTE_H264_ENCODE &&
           m.lastHasPoolRef && m.lastPoolType == GARNET_AVD_BUFPOOL_PRIMARY &&
           m.lastPoolIndex == 1u && m.lastBitstreamData == priBufPtrs[1] &&
           m.lastBitstreamBytes == 4096u && m.lastEncodeOutData == priBufPtrs[1] &&
           m.lastEncodeOutCapacity == 4096u);
    oneQ.token = oneTok[0];
    assert(accel->queryCommandCompletion(dp, &oneQList) == GARNET_AVD_OK);

    /* Valid H.264 + HEVC decode batch: HEVC decode without verified pool offset passes NULL/0. */
    struct garnet_avd_command hevcCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = ctxHandles[1],
    };
    const struct garnet_avd_command *goodBatch[2] = { &h264Cmd, &hevcCmd };
    cmdList.items = goodBatch;
    assert(accel->scheduleCommands(dp, &cmdList, &tokList) == GARNET_AVD_OK);
    assert(m.submitCalls == 4);
    assert(m.lastRoute == GARNET_AVD_ROUTE_HEVC_DECODE);
    assert(!m.lastHasPoolRef && m.lastBitstreamData == NULL && m.lastBitstreamBytes == 0u);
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
    assert(accel->freeBufferPool(dp, GARNET_AVD_BUFPOOL_SECONDARY) == GARNET_AVD_OK);
    struct garnet_avd_delete_contexts_in delIn = { .count = 4u, .handles = ctxHandles };
    assert(accel->deleteMediaContexts(dp, &delIn) == GARNET_AVD_OK);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);

    assert(m.openCalls == 1 && m.closeCalls == 1);
    assert(m.createCtxCalls == m.destroyCtxCalls);

    /* Decode-only mode omits encode caps, rolls back backend create_context error, and cleans up pools on destroyDataPath. */
    init_mock_state(&m);
    m.allowEncode = false;
    accel = NULL;
    memset(&cap, 0, sizeof(cap));
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);
    assert(cap.capsTable->engineCount == 2u);
    assert(cap.capsTable->functionCount == 6u);
    dp = NULL;
    dpIn.accelerator = accel;
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    const struct garnet_avd_context_config *decOnlyItems[2] = { &h264Cfg, &hevcCfg };
    void *decOnlyHandles[2] = {0};
    struct garnet_avd_context_config_array decOnlyArr = {
        .count = 2u,
        .items = decOnlyItems,
        .outHandles = decOnlyHandles,
    };
    struct garnet_avd_create_contexts_io decOnlyIo = { .configs = &decOnlyArr };

    m.createCtxFailAt = 2;
    assert(accel->createMediaContexts(dp, &decOnlyIo) == GARNET_AVD_ERR_CONTEXT_FAIL);
    assert(m.createCtxCalls == 2 && m.destroyCtxCalls == 1); /* 1st created ctx rolled back */
    assert(m.openCalls == 1 && m.closeCalls == 1); /* rolled back to 0 refs -> device closed */

    m.createCtxFailAt = 0;
    assert(accel->createMediaContexts(dp, &decOnlyIo) == GARNET_AVD_OK);
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_OK);
    assert(accel->allocateSurfacePool(dp, &surfAlloc) == GARNET_AVD_OK);
    /* Destroy data path without explicitly deleting contexts or freeing buffer/surface pools: ASan/LSan verifies zero leaks. */
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 2 && m.closeCalls == 2);
    assert(m.createCtxCalls == 4 && m.destroyCtxCalls == 3);
    garnet_va_gva_set_backend(NULL);
}

static void test_iosurface_handoff_and_caps(void) {
    struct garnet_avd_codec_caps caps;
    assert(garnet_avd_codec_caps_for_route(GARNET_AVD_ROUTE_H264_DECODE, &caps));
    assert(caps.maxWidth == 4096u && caps.maxHeight == 4096u && caps.maxBitDepth == 8u &&
           caps.maxLevel == GARNET_AVD_H264_MAX_LEVEL);
    assert(garnet_avd_codec_caps_for_route(GARNET_AVD_ROUTE_HEVC_DECODE, &caps));
    assert(caps.maxWidth == 8192u && caps.maxHeight == 4352u && caps.maxBitDepth == 10u &&
           caps.maxLevel == GARNET_AVD_HEVC_MAX_LEVEL);
    assert(garnet_avd_codec_caps_for_route(GARNET_AVD_ROUTE_HEVC_ENCODE, &caps));
    assert(caps.minWidth == 384u && caps.maxWidth == 4096u && caps.maxHeight == 2304u && caps.maxBitDepth == 10u);
    assert(!garnet_avd_codec_caps_for_route(GARNET_AVD_ROUTE_REJECT, &caps));

    /* Valid 4K 10-bit HEVC IOSurface handoff (x420). */
    struct garnet_avd_iosurface_handoff h = {
        .surfaceId = 0x101u,
        .pixelFormat = GARNET_AVD_FOURCC_X420,
        .width = 3840u,
        .height = 2160u,
        .planeCount = 2u,
        .planeOffset = { 0u, 7680u * 2160u },
        .planePitch = { 7680u, 7680u },
        .planeHeight = { 2160u, 1080u },
        .backingBytes = 7680ull * 2160ull + 7680ull * 1080ull,
    };
    assert(garnet_avd_validate_iosurface_handoff(&h, GARNET_AVD_ROUTE_HEVC_DECODE));
    /* H.264 decode rejects 10-bit x420 handoff. */
    assert(!garnet_avd_validate_iosurface_handoff(&h, GARNET_AVD_ROUTE_H264_DECODE));

    /* Valid 1080p 8-bit H.264 NV12 handoff. */
    struct garnet_avd_iosurface_handoff nv12 = {
        .surfaceId = 0x102u,
        .pixelFormat = GARNET_AVD_FOURCC_NV12,
        .width = 1920u,
        .height = 1080u,
        .planeCount = 2u,
        .planeOffset = { 0u, 2048u * 1088u },
        .planePitch = { 2048u, 2048u },
        .planeHeight = { 1088u, 544u },
        .backingBytes = 2048ull * 1088ull + 2048ull * 544ull,
    };
    assert(garnet_avd_validate_iosurface_handoff(&nv12, GARNET_AVD_ROUTE_H264_DECODE));

    /* Fail-closed cases: zero surfaceId, unaligned pitch, short pitch, overlapping planes, OOB backing, odd height. */
    struct garnet_avd_iosurface_handoff bad = nv12;
    bad.surfaceId = 0u;
    assert(!garnet_avd_validate_iosurface_handoff(&bad, GARNET_AVD_ROUTE_H264_DECODE));

    bad = nv12;
    bad.planePitch[0] = 1920u; /* not 256-byte aligned */
    assert(!garnet_avd_validate_iosurface_handoff(&bad, GARNET_AVD_ROUTE_H264_DECODE));

    bad = nv12;
    bad.planePitch[0] = 1792u; /* < width */
    assert(!garnet_avd_validate_iosurface_handoff(&bad, GARNET_AVD_ROUTE_H264_DECODE));

    bad = nv12;
    bad.planeOffset[1] = 2048u * 1087u; /* overlaps plane 0 */
    assert(!garnet_avd_validate_iosurface_handoff(&bad, GARNET_AVD_ROUTE_H264_DECODE));

    bad = nv12;
    bad.backingBytes -= 1u; /* truncated backing */
    assert(!garnet_avd_validate_iosurface_handoff(&bad, GARNET_AVD_ROUTE_H264_DECODE));

    bad = nv12;
    bad.height = 1081u; /* odd 4:2:0 height */
    assert(!garnet_avd_validate_iosurface_handoff(&bad, GARNET_AVD_ROUTE_H264_DECODE));

    /* Bitstream slice window bounds checks. */
    uint32_t effOff = 0u, effLen = 0u;
    assert(garnet_avd_validate_bitstream_window(0u, 0u, 8192u, &effOff, &effLen) &&
           effOff == 0u && effLen == 8192u);
    assert(garnet_avd_validate_bitstream_window(128u, 1024u, 8192u, &effOff, &effLen) &&
           effOff == 128u && effLen == 1024u);
    assert(!garnet_avd_validate_bitstream_window(128u, 0u, 8192u, &effOff, &effLen));
    assert(!garnet_avd_validate_bitstream_window(8192u, 1u, 8192u, &effOff, &effLen));
    assert(!garnet_avd_validate_bitstream_window(UINT32_MAX - 16u, 32u, 8192u, &effOff, &effLen));
}

static void test_pool_exhaustion_handles_and_lifecycle(void) {
    struct mock_backend_state m;
    init_mock_state(&m);
    m.allowEncode = true;
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x3001u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);

    struct garnet_avd_data_path *dp = NULL, *dp2 = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);
    assert(accel->createDataPath(&dp2, &dpIn) == GARNET_AVD_OK);

    /* Surface alignment overflow / max-dim / odd width bounds. */
    uint32_t outW[2] = {0}, outH[2] = {0}, outS[2] = {0}, outA[2] = {0};
    struct garnet_avd_surface_alignment alignIo = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = (uint32_t)GARNET_AVD_DEC_HEVC,
        .width = 8193u,
        .height = 1080u,
        .pixelFormat = GARNET_AVD_FOURCC_NV12,
        .planeCount = 2u,
        .outWidths = outW, .outHeights = outH, .outStrides = outS, .outAligns = outA,
    };
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_ERR_BAD_FORMAT);
    alignIo.width = 1921u;
    alignIo.height = 1081u;
    assert(accel->getSurfaceAlignment(dp, &alignIo) == GARNET_AVD_OK);
    assert(outW[1] == 961u && outH[0] == 1088u && outH[1] == 544u);

    /* Aggregate buffer pool budget (>256 MiB rejected) and pool recycle on re-allocation. */
    void *bigPtrs[32] = {0};
    struct garnet_avd_buffer_pool_alloc bigAlloc = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = GARNET_AVD_POOL_MAX_BYTES,
        .bufferCount = 5u, /* 5 * 64 MiB = 320 MiB > 256 MiB cap */
        .outBufferPtrs = bigPtrs,
    };
    assert(accel->allocateBufferPool(dp, &bigAlloc) == GARNET_AVD_ERR_INVALID_ARG);

    void *bufPtrs[4] = {0};
    struct garnet_avd_buffer_pool_alloc pAlloc = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = 4096u,
        .bufferCount = 2u,
        .outBufferPtrs = bufPtrs,
    };
    assert(accel->allocateBufferPool(dp, &pAlloc) == GARNET_AVD_OK);
    /* Re-allocate larger pool in same slot without explicit free -> clean recycle, zero leaks. */
    pAlloc.bufferSize = 8192u;
    pAlloc.bufferCount = 4u;
    assert(accel->allocateBufferPool(dp, &pAlloc) == GARNET_AVD_OK);
    assert(bufPtrs[3] != NULL);

    /* Surface pool rejects misaligned and duplicate outCpuPtr descriptors and aggregate overflow. */
    uintptr_t surfEntries[7 * 2];
    memset(surfEntries, 0, sizeof(surfEntries));
    void *surfPtrs[2] = {0};
    struct garnet_avd_surface_pool_alloc sAlloc = {
        .poolType = GARNET_AVD_SURFPOOL_MAIN,
        .width = 320u,
        .height = 180u,
        .surfaceCount = 2u,
        .entries = surfEntries,
    };
    surfEntries[0 * 7 + 6] = (uintptr_t)&surfPtrs[0] + 1u; /* misaligned */
    surfEntries[1 * 7 + 6] = (uintptr_t)&surfPtrs[1];
    assert(accel->allocateSurfacePool(dp, &sAlloc) == GARNET_AVD_ERR_INVALID_ARG);

    surfEntries[0 * 7 + 6] = (uintptr_t)&surfPtrs[0];
    surfEntries[1 * 7 + 6] = (uintptr_t)&surfPtrs[0]; /* duplicate target */
    assert(accel->allocateSurfacePool(dp, &sAlloc) == GARNET_AVD_ERR_INVALID_ARG);

    surfEntries[1 * 7 + 6] = (uintptr_t)&surfPtrs[1];
    assert(accel->allocateSurfacePool(dp, &sAlloc) == GARNET_AVD_OK);
    /* Recycle surface pool via re-allocation. */
    sAlloc.width = 640u;
    sAlloc.height = 360u;
    assert(accel->allocateSurfacePool(dp, &sAlloc) == GARNET_AVD_OK);

    /* Context parameter validation: reject 10-bit H.264, oversized resolution, odd dims, bad fourcc. */
    struct garnet_avd_context_config badCtx = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 10u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *oneCfg[1] = { &badCtx };
    void *oneHandle[1] = {0};
    struct garnet_avd_context_config_array oneArr = { .count = 1u, .items = oneCfg, .outHandles = oneHandle };
    struct garnet_avd_create_contexts_io oneIo = { .configs = &oneArr };
    assert(accel->createMediaContexts(dp, &oneIo) == GARNET_AVD_ERR_CONTEXT_FAIL);

    badCtx.param0 = 8u;
    badCtx.width = 8192u; /* H.264 max is 4096 */
    assert(accel->createMediaContexts(dp, &oneIo) == GARNET_AVD_ERR_CONTEXT_FAIL);

    badCtx.width = 1920u;
    badCtx.dstFourCC = GARNET_AVD_FOURCC_2VUY;
    assert(accel->createMediaContexts(dp, &oneIo) == GARNET_AVD_ERR_CONTEXT_FAIL);

    /* Exhaust all 32 context slots, verify 33rd fails cleanly, then delete & recycle. */
    struct garnet_avd_context_config goodH264 = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 8u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *cfgs32[32];
    void *handles32[32] = {0};
    for (uint32_t i = 0u; i < 32u; ++i) cfgs32[i] = &goodH264;
    struct garnet_avd_context_config_array arr32 = { .count = 32u, .items = cfgs32, .outHandles = handles32 };
    struct garnet_avd_create_contexts_io io32 = { .configs = &arr32 };
    assert(accel->createMediaContexts(dp, &io32) == GARNET_AVD_OK);

    oneCfg[0] = &goodH264;
    assert(accel->createMediaContexts(dp, &oneIo) == GARNET_AVD_ERR_CONTEXT_FAIL);

    /* Atomic deleteMediaContexts: misaligned handle at index 1 must NOT delete handle 0. */
    void *badDelHandles[2] = { handles32[0], (uint8_t *)handles32[1] + 1u };
    struct garnet_avd_delete_contexts_in badDel = { .count = 2u, .handles = badDelHandles };
    assert(accel->deleteMediaContexts(dp, &badDel) == GARNET_AVD_ERR_INVALID_ARG);
    /* Foreign data path handle also rejected atomically. */
    void *dp2Handle[1] = {0};
    struct garnet_avd_context_config_array dp2Arr = { .count = 1u, .items = oneCfg, .outHandles = dp2Handle };
    struct garnet_avd_create_contexts_io dp2Io = { .configs = &dp2Arr };
    assert(accel->createMediaContexts(dp2, &dp2Io) == GARNET_AVD_OK);
    badDelHandles[1] = dp2Handle[0];
    assert(accel->deleteMediaContexts(dp, &badDel) == GARNET_AVD_ERR_INVALID_ARG);

    /* Now legitimately delete 30 slots and verify slots recycle for HEVC + postproc contexts. */
    struct garnet_avd_delete_contexts_in del30 = { .count = 30u, .handles = &handles32[2] };
    assert(accel->deleteMediaContexts(dp, &del30) == GARNET_AVD_OK);

    struct garnet_avd_context_config goodHevc = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .param0 = 10u,
        .width = 7680u,
        .height = 4320u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_X420,
    };
    struct garnet_avd_context_config goodPp = {
        .domain = GARNET_AVD_DOMAIN_POSTPROC,
        .functionBit = GARNET_AVD_PP_OUTPUT,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_NV12,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *recCfgs[2] = { &goodHevc, &goodPp };
    void *recHandles[2] = {0};
    struct garnet_avd_context_config_array recArr = { .count = 2u, .items = recCfgs, .outHandles = recHandles };
    struct garnet_avd_create_contexts_io recIo = { .configs = &recArr };
    assert(accel->createMediaContexts(dp, &recIo) == GARNET_AVD_OK);

    /* Function parameter 0x0b returns OK (no-op) for encode domain and rejects misaligned/mismatched mediaContext. */
    uint32_t encCaps[7] = { 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u };
    struct garnet_avd_function_param encFp = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_HEVC,
        .mediaContext = NULL,
        .paramTag = GARNET_AVD_FPARAM_CAPS,
        .paramData = encCaps,
    };
    struct garnet_avd_function_param_list encFpList = { .count = 1u, .items = &encFp };
    assert(accel->getFunctionParameter(dp, &encFpList) == GARNET_AVD_OK);
    encFp.mediaContext = (uint8_t *)handles32[0] + 1u; /* misaligned */
    assert(accel->getFunctionParameter(dp, &encFpList) == GARNET_AVD_ERR_INVALID_ARG);
    encFp.mediaContext = handles32[0]; /* route mismatch (H264 decode vs HEVC encode) */
    assert(accel->getFunctionParameter(dp, &encFpList) == GARNET_AVD_ERR_INVALID_ARG);

    /* Bitstream slice table in codecParams + chainedOutputCmd & dependency cycle validation. */
    struct test_h264_dec_fixture h264Fix;
    init_h264_dec_fixture(&h264Fix, GARNET_AVD_BUFPOOL_PRIMARY, 2u, 256u, 1024u);

    struct garnet_avd_command ppCmd = {
        .domain = GARNET_AVD_DOMAIN_POSTPROC,
        .functionBit = GARNET_AVD_PP_OUTPUT,
        .mediaContext = recHandles[1],
    };
    struct garnet_avd_command decCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = handles32[0],
        .codecParams = h264Fix.params,
        .chainedOutputCmd = &ppCmd,
    };
    const struct garnet_avd_command *oneCmd[1] = { &decCmd };
    void *toks64[64] = {0};
    struct garnet_avd_command_list cList = { .count = 1u, .items = oneCmd };
    struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = toks64 };

    /* Self-dependency rejected. */
    decCmd.dependencyCmd = &decCmd;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_INVALID_ARG);
    decCmd.dependencyCmd = NULL;

    /* Nested chain rejected. */
    ppCmd.chainedOutputCmd = &ppCmd;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_INVALID_ARG);
    ppCmd.chainedOutputCmd = NULL;

    /* OOB bitstream slice window rejected before submit. */
    h264Fix.slices[0].sliceOffset = 8000u;
    h264Fix.slices[0].sliceBytes = 512u; /* 8000 + 512 > 8192 */
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_INVALID_ARG);
    assert(m.submitCalls == 0);

    /* Valid slice window propagates offset & exact pointer into pool buffer. */
    h264Fix.slices[0].sliceOffset = 256u;
    h264Fix.slices[0].sliceBytes = 1024u;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastBitstreamOffset == 256u && m.lastBitstreamBytes == 1024u &&
           m.lastBitstreamData == (const uint8_t *)bufPtrs[2] + 256u);

    /* Exhaust remaining 63 token slots; 65th must fail closed with UNAVAILABLE (zero overwrite). */
    for (uint32_t i = 1u; i < 64u; ++i) {
        tList.tokens = &toks64[i];
        assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    }
    void *overflowTok[1] = {0};
    tList.tokens = overflowTok;
    const int submitsBeforeFull = m.submitCalls;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_UNAVAILABLE);
    assert(m.submitCalls == submitsBeforeFull);

    /* Duplicate & misaligned query tokens rejected before retiring anything. */
    struct garnet_avd_command_query dupQ[2] = {
        { .token = toks64[0], .waitMode = 0u },
        { .token = toks64[0], .waitMode = 0u },
    };
    struct garnet_avd_command_query_list dupQList = { .count = 2u, .items = dupQ };
    assert(accel->queryCommandCompletion(dp, &dupQList) == GARNET_AVD_ERR_INVALID_ARG);

    struct garnet_avd_command_query badQ = { .token = (uint8_t *)toks64[0] + 1u, .waitMode = 0u };
    struct garnet_avd_command_query_list badQList = { .count = 1u, .items = &badQ };
    assert(accel->queryCommandCompletion(dp, &badQList) == GARNET_AVD_ERR_INVALID_ARG);

    /* PENDING query keeps slot active; token pool stays full. */
    m.queryStatus = GARNET_AVD_CMD_STATUS_PENDING;
    struct garnet_avd_command_query q0 = { .token = toks64[10], .waitMode = 0u };
    struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q0 };
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);
    assert(q0.outStatus == GARNET_AVD_CMD_STATUS_PENDING);
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_UNAVAILABLE);

    /* FAILED status retires slot cleanly so a new HEVC decode command can reuse it. */
    m.queryStatus = GARNET_AVD_CMD_STATUS_FAILED;
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);
    assert(q0.outStatus == GARNET_AVD_CMD_STATUS_FAILED && q0.outDetail == 4u);

    struct garnet_avd_command hevcCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = recHandles[0],
    };
    const struct garnet_avd_command *oneHevc[1] = { &hevcCmd };
    cList.items = oneHevc;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(overflowTok[0] == toks64[10]); /* recycled exact freed slot */
    m.queryStatus = GARNET_AVD_CMD_STATUS_COMPLETE;
    q0.token = overflowTok[0];
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);
    assert(q0.outStatus == GARNET_AVD_CMD_STATUS_COMPLETE && q0.outDetail == 0u);

    assert(accel->destroyDataPath(dp2) == GARNET_AVD_OK);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 1);
    assert(m.createCtxCalls == m.destroyCtxCalls);
    garnet_va_gva_set_backend(NULL);
}

struct heic_worker_args {
    struct garnet_avd_accelerator *accel;
    struct garnet_avd_data_path *dp;
    uint32_t workerId;
    uint32_t iterations;
};

static void *heic_worker_thread(void *arg) {
    struct heic_worker_args *w = (struct heic_worker_args *)arg;
    const uint8_t fillTag = (uint8_t)(0x30u + w->workerId);

    struct garnet_avd_context_config cfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 8u,
        .width = 1024u + w->workerId * 16u,
        .height = 512u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };

    for (uint32_t it = 0u; it < w->iterations; ++it) {
        const struct garnet_avd_context_config *items[1] = { &cfg };
        void *handle[1] = { NULL };
        struct garnet_avd_context_config_array arr = { .count = 1u, .items = items, .outHandles = handle };
        struct garnet_avd_create_contexts_io cio = { .configs = &arr };
        assert(w->accel->createMediaContexts(w->dp, &cio) == GARNET_AVD_OK);
        assert(handle[0] != NULL);

        void *bufPtrs[2] = { NULL, NULL };
        const uint32_t bufSize = 4096u + w->workerId * 1024u;
        struct garnet_avd_buffer_pool_alloc pAlloc = {
            .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
            .bufferSize = bufSize,
            .bufferCount = 2u,
            .outBufferPtrs = bufPtrs,
        };
        assert(w->accel->allocateBufferPool(w->dp, &pAlloc) == GARNET_AVD_OK);
        assert(bufPtrs[0] != NULL && bufPtrs[1] != NULL);
        memset(bufPtrs[0], fillTag, bufSize);

        struct test_h264_dec_fixture fix;
        init_h264_dec_fixture(&fix, GARNET_AVD_BUFPOOL_PRIMARY, 0u, 64u * w->workerId, 512u);

        struct garnet_avd_command cmd = {
            .domain = GARNET_AVD_DOMAIN_DECODE,
            .functionBit = GARNET_AVD_DEC_H264,
            .mediaContext = handle[0],
            .codecParams = fix.params,
        };
        const struct garnet_avd_command *cmdItems[1] = { &cmd };
        void *tok[1] = { NULL };
        struct garnet_avd_command_list cList = { .count = 1u, .items = cmdItems };
        struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = tok };
        assert(w->accel->scheduleCommands(w->dp, &cList, &tList) == GARNET_AVD_OK);
        assert(tok[0] != NULL);

        struct garnet_avd_command_query q = { .token = tok[0], .waitMode = 1u };
        struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q };
        assert(w->accel->queryCommandCompletion(w->dp, &qList) == GARNET_AVD_OK);
        assert(q.outStatus == GARNET_AVD_CMD_STATUS_COMPLETE);

        assert(w->accel->freeBufferPool(w->dp, GARNET_AVD_BUFPOOL_PRIMARY) == GARNET_AVD_OK);
        struct garnet_avd_delete_contexts_in delIn = { .count = 1u, .handles = handle };
        assert(w->accel->deleteMediaContexts(w->dp, &delIn) == GARNET_AVD_OK);
    }
    return NULL;
}

static void test_lazy_device_open_and_refcount(void) {
    struct mock_backend_state m;
    init_mock_state(&m);
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x4001u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    memset(&cap, 0, sizeof(cap));

    /* Capability probe only (no media contexts) must hold zero backend sessions. */
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);
    assert(m.openCalls == 0 && m.closeCalls == 0);

    struct garnet_avd_data_path *dp1 = NULL, *dp2 = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp1, &dpIn) == GARNET_AVD_OK);
    assert(accel->createDataPath(&dp2, &dpIn) == GARNET_AVD_OK);
    assert(m.openCalls == 0 && m.closeCalls == 0);

    uint32_t capOut[7] = {0};
    struct garnet_avd_function_param fp = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .paramTag = GARNET_AVD_FPARAM_CAPS,
        .paramData = capOut,
    };
    struct garnet_avd_function_param_list fpl = { .count = 1u, .items = &fp };
    assert(accel->getFunctionParameter(dp1, &fpl) == GARNET_AVD_OK);
    assert(m.openCalls == 0 && m.closeCalls == 0);

    /* First createMediaContexts acquires the device once; second datapath shares the ref. */
    struct garnet_avd_context_config hevcCfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .param0 = 8u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *cfgs[1] = { &hevcCfg };
    void *h1[1] = { NULL }, *h2[1] = { NULL };
    struct garnet_avd_context_config_array arr1 = { .count = 1u, .items = cfgs, .outHandles = h1 };
    struct garnet_avd_create_contexts_io io1 = { .configs = &arr1 };
    assert(accel->createMediaContexts(dp1, &io1) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 0);

    struct garnet_avd_context_config_array arr2 = { .count = 1u, .items = cfgs, .outHandles = h2 };
    struct garnet_avd_create_contexts_io io2 = { .configs = &arr2 };
    assert(accel->createMediaContexts(dp2, &io2) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 0);

    /* Deleting first context keeps device open; deleting last closes it cleanly. */
    struct garnet_avd_delete_contexts_in del1 = { .count = 1u, .handles = h1 };
    struct garnet_avd_delete_contexts_in del2 = { .count = 1u, .handles = h2 };
    assert(accel->deleteMediaContexts(dp1, &del1) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 0);
    assert(accel->deleteMediaContexts(dp2, &del2) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 1);

    /* Re-creating a context lazily re-opens the device, and an active token pins it until retired. */
    assert(accel->createMediaContexts(dp1, &io1) == GARNET_AVD_OK);
    assert(m.openCalls == 2 && m.closeCalls == 1);
    struct garnet_avd_command cmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = h1[0],
    };
    const struct garnet_avd_command *cmdItems[1] = { &cmd };
    void *tok[1] = { NULL };
    struct garnet_avd_command_list cList = { .count = 1u, .items = cmdItems };
    struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = tok };
    assert(accel->scheduleCommands(dp1, &cList, &tList) == GARNET_AVD_OK);
    assert(accel->deleteMediaContexts(dp1, &del1) == GARNET_AVD_OK);
    assert(m.closeCalls == 1); /* unretired fence token still pins device */
    struct garnet_avd_command_query q = { .token = tok[0], .waitMode = 1u };
    struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q };
    assert(accel->queryCommandCompletion(dp1, &qList) == GARNET_AVD_OK);
    assert(m.closeCalls == 2); /* retiring last token closes device */

    assert(accel->destroyDataPath(dp2) == GARNET_AVD_OK);
    assert(accel->destroyDataPath(dp1) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 2 && m.closeCalls == 2);
    garnet_va_gva_set_backend(NULL);
}

static void test_concurrent_heic_pool_isolation(void) {
    struct mock_backend_state m;
    init_mock_state(&m);
    m.verifyTaggedPayload = true;
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x4002u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);

    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    enum { WORKER_COUNT = 4, ITERATIONS = 25 };
    pthread_t threads[WORKER_COUNT];
    struct heic_worker_args args[WORKER_COUNT];
    for (uint32_t i = 0u; i < WORKER_COUNT; ++i) {
        args[i] = (struct heic_worker_args){
            .accel = accel,
            .dp = dp,
            .workerId = i,
            .iterations = ITERATIONS,
        };
        assert(pthread_create(&threads[i], NULL, heic_worker_thread, &args[i]) == 0);
    }
    for (uint32_t i = 0u; i < WORKER_COUNT; ++i) {
        assert(pthread_join(threads[i], NULL) == 0);
    }

    assert(m.submitCalls == WORKER_COUNT * ITERATIONS);
    assert(m.queryCalls == WORKER_COUNT * ITERATIONS);
    assert(m.createCtxCalls == WORKER_COUNT * ITERATIONS);
    assert(m.destroyCtxCalls == WORKER_COUNT * ITERATIONS);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == m.closeCalls && m.openCalls >= 1);
    garnet_va_gva_set_backend(NULL);
}

struct safe_read_range_guard {
    uintptr_t validBase;
    size_t validLen;
    int reads;
};

static bool guarded_safe_read_hook(void *userCtx, const void *src, void *dst, size_t len) {
    struct safe_read_range_guard *g = (struct safe_read_range_guard *)userCtx;
    g->reads++;
    const uintptr_t addr = (uintptr_t)src;
    if (addr < g->validBase) return false;
    const size_t off = (size_t)(addr - g->validBase);
    if (off > g->validLen || len > g->validLen - off) return false;
    memcpy(dst, src, len);
    return true;
}

static void test_safe_read_bad_pointers(void) {
    /* Direct safe-read bounds checks. */
    uint8_t dst[64];
    memset(dst, 0xCC, sizeof(dst));
    assert(!garnet_avd_safe_read(NULL, dst, 4u));
    assert(dst[0] == 0u && dst[3] == 0u);
    assert(!garnet_avd_safe_read((const void *)0x270u, dst, 4u));
    assert(!garnet_avd_safe_read((const void *)(UINTPTR_MAX - 2u), dst, 8u));
    assert(!garnet_avd_safe_read(dst, dst, GARNET_AVD_SAFE_READ_MAX_BYTES + 1u));
    assert(!garnet_avd_safe_read_at((const void *)(UINTPTR_MAX - 16u), 32u, dst, 4u));

    /* Slice-table safe-read bounds & fault rejection. */
    uint32_t validSlices[4] = { 0u, 128u, 256u, 512u };
    uint32_t outSlices[4] = { 0u };
    struct safe_read_range_guard sliceGuard = {
        .validBase = (uintptr_t)validSlices,
        .validLen = sizeof(validSlices),
    };
    garnet_va_gva_set_safe_read_hook(guarded_safe_read_hook, &sliceGuard);
    assert(garnet_avd_safe_read_slice_table(validSlices, 4u, sizeof(uint32_t),
                                            outSlices, sizeof(outSlices)) == GARNET_AVD_OK);
    assert(outSlices[0] == 0u && outSlices[3] == 512u);
    /* Truncated slice table (only 3 entries mapped, 4 requested) fails cleanly with BAD_PARAM. */
    sliceGuard.validLen = 3u * sizeof(uint32_t);
    assert(garnet_avd_safe_read_slice_table(validSlices, 4u, sizeof(uint32_t),
                                            outSlices, sizeof(outSlices)) == GARNET_AVD_ERR_BAD_PARAM);
    /* Excessive slice count and bad/stale pointer rejected. */
    assert(garnet_avd_safe_read_slice_table(validSlices, GARNET_AVD_MAX_SLICES + 1u, sizeof(uint32_t),
                                            outSlices, sizeof(outSlices)) == GARNET_AVD_ERR_BAD_PARAM);
    assert(garnet_avd_safe_read_slice_table((const void *)0xdeadbeef0000ull, 2u, sizeof(uint32_t),
                                            outSlices, sizeof(outSlices)) == GARNET_AVD_ERR_BAD_PARAM);
    garnet_va_gva_set_safe_read_hook(NULL, NULL);

    /* ScheduleCommands must reject bad, stale, or truncated codecParams with BAD_PARAM (0 submits). */
    struct mock_backend_state m;
    init_mock_state(&m);
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x4003u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);

    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    struct garnet_avd_context_config h264Cfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 8u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    struct garnet_avd_context_config hevcCfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .param0 = 10u,
        .width = 3840u,
        .height = 2160u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_X420,
    };
    const struct garnet_avd_context_config *cfgs[2] = { &h264Cfg, &hevcCfg };
    void *h[2] = { NULL, NULL };
    struct garnet_avd_context_config_array arr = { .count = 2u, .items = cfgs, .outHandles = h };
    struct garnet_avd_create_contexts_io cio = { .configs = &arr };
    assert(accel->createMediaContexts(dp, &cio) == GARNET_AVD_OK);

    void *bufPtrs[1] = { NULL };
    struct garnet_avd_buffer_pool_alloc pAlloc = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = 4096u,
        .bufferCount = 1u,
        .outBufferPtrs = bufPtrs,
    };
    assert(garnet_avd_allocate_context_buffer_pool(dp, h[0], &pAlloc) == GARNET_AVD_OK);

    /* 1. Low non-NULL pointer (NULL + offset) */
    struct garnet_avd_command badCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = h[0],
        .codecParams = (const void *)0x100u,
    };
    const struct garnet_avd_command *items[1] = { &badCmd };
    void *tok[1] = { NULL };
    struct garnet_avd_command_list cList = { .count = 1u, .items = items };
    struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = tok };
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);
    assert(m.submitCalls == 0);

    /* 2. Stale / unmapped high pointer via injectable safe-read hook */
    struct test_h264_dec_fixture h264Fix;
    init_h264_dec_fixture(&h264Fix, GARNET_AVD_BUFPOOL_PRIMARY, 0u, 0u, 512u);

    struct safe_read_range_guard paramGuard = {
        .validBase = (uintptr_t)&h264Fix,
        .validLen = GARNET_AVD_H264_DEC_SLICE_PTRS_OFF, /* truncated right before slicePtrs! */
    };
    garnet_va_gva_set_safe_read_hook(guarded_safe_read_hook, &paramGuard);

    badCmd.codecParams = (const void *)0x7fff00001000ull; /* unmapped stale pointer */
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);
    assert(m.submitCalls == 0);

    /* 3. Truncated H.264 codecParams fails cleanly at +0x290 without submitting. */
    badCmd.codecParams = h264Fix.params;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);
    assert(m.submitCalls == 0 && paramGuard.reads > 0);

    /* 4. Unmapped non-NULL HEVC codecParams also fails cleanly with BAD_PARAM. */
    struct garnet_avd_command badHevc = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = h[1],
        .codecParams = (const void *)0x7fff00002000ull,
    };
    items[0] = &badHevc;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);
    assert(m.submitCalls == 0);

    /* 5. Full valid range succeeds cleanly. */
    paramGuard.validLen = sizeof(h264Fix);
    items[0] = &badCmd;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.submitCalls == 1 && m.lastBitstreamBytes == 512u);

    struct garnet_avd_command_query q = { .token = tok[0], .waitMode = 1u };
    struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q };
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);

    garnet_va_gva_set_safe_read_hook(NULL, NULL);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    garnet_va_gva_set_backend(NULL);
}

static void test_explicit_per_context_buffer_pools(void) {
    struct mock_backend_state m;
    init_mock_state(&m);
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x4004u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);

    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    struct garnet_avd_context_config cfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 8u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *cfgs[2] = { &cfg, &cfg };
    void *h[2] = { NULL, NULL };
    struct garnet_avd_context_config_array arr = { .count = 2u, .items = cfgs, .outHandles = h };
    struct garnet_avd_create_contexts_io cio = { .configs = &arr };
    assert(accel->createMediaContexts(dp, &cio) == GARNET_AVD_OK);

    /* Allocate PRIMARY pool independently for h[0] and h[1] on the same dp and thread. */
    void *ptrA[1] = { NULL }, *ptrB[1] = { NULL };
    struct garnet_avd_buffer_pool_alloc allocA = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = 4096u,
        .bufferCount = 1u,
        .outBufferPtrs = ptrA,
    };
    struct garnet_avd_buffer_pool_alloc allocB = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = 8192u,
        .bufferCount = 1u,
        .outBufferPtrs = ptrB,
    };
    assert(garnet_avd_allocate_context_buffer_pool(dp, h[0], &allocA) == GARNET_AVD_OK);
    assert(garnet_avd_allocate_context_buffer_pool(dp, h[1], &allocB) == GARNET_AVD_OK);
    assert(ptrA[0] != NULL && ptrB[0] != NULL && ptrA[0] != ptrB[0]);
    memset(ptrA[0], 0xAA, 4096u);
    memset(ptrB[0], 0xBB, 8192u);

    /* Freeing h[0]'s pool must NOT disturb h[1]'s active pool. */
    assert(garnet_avd_free_context_buffer_pool(dp, h[0], GARNET_AVD_BUFPOOL_PRIMARY) == GARNET_AVD_OK);

    struct test_h264_dec_fixture fix;
    init_h264_dec_fixture(&fix, GARNET_AVD_BUFPOOL_PRIMARY, 0u, 0u, 1024u);

    struct garnet_avd_command cmd0 = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = h[0],
        .codecParams = fix.params,
    };
    struct garnet_avd_command cmd1 = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = h[1],
        .codecParams = fix.params,
    };
    const struct garnet_avd_command *one[1] = { &cmd0 };
    void *tok[1] = { NULL };
    struct garnet_avd_command_list cList = { .count = 1u, .items = one };
    struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = tok };
    /* h[0] has no pool anymore -> fails closed; h[1] still resolves its exact ptrB[0]. */
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);
    one[0] = &cmd1;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastBitstreamData == ptrB[0] && m.lastBitstreamBytes == 1024u);
    assert(((const uint8_t *)m.lastBitstreamData)[0] == 0xBBu);

    struct garnet_avd_command_query q = { .token = tok[0], .waitMode = 1u };
    struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q };
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);

    /* Deleting h[1] automatically releases its context-owned pool (LSan verifies 0 leaks). */
    struct garnet_avd_delete_contexts_in delIn = { .count = 2u, .handles = h };
    assert(accel->deleteMediaContexts(dp, &delIn) == GARNET_AVD_OK);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 1);
    garnet_va_gva_set_backend(NULL);
}

static void test_macos26_abi_and_live_roundtrip(void) {
    /* Zero-copy HEIC tile sub-rect plane offset math (8-bit NV12 and 10-bit P010). */
    const uint64_t nv12Base[2] = { 0ull, 2048ull * 1088ull };
    const uint32_t nv12Pitch[2] = { 2048u, 2048u };
    const uint64_t nv12Total = 2048ull * 1088ull + 2048ull * 544ull;
    uint64_t tileOff[2] = { 0ull, 0ull };
    assert(garnet_avd_compute_tile_plane_offsets(1920u, 1080u, nv12Total, nv12Base, nv12Pitch,
                                                 false, 512u, 512u, 512u, 512u, tileOff));
    assert(tileOff[0] == 512ull * 2048ull + 512ull);
    assert(tileOff[1] == nv12Base[1] + 256ull * 2048ull + 512ull);

    const uint64_t p010Base[2] = { 0ull, 4096ull * 2160ull };
    const uint32_t p010Pitch[2] = { 4096u, 4096u };
    const uint64_t p010Total = 4096ull * 2160ull + 4096ull * 1080ull;
    assert(garnet_avd_compute_tile_plane_offsets(2048u, 2160u, p010Total, p010Base, p010Pitch,
                                                 true, 512u, 512u, 512u, 512u, tileOff));
    assert(tileOff[0] == 512ull * 4096ull + 1024ull);
    assert(tileOff[1] == p010Base[1] + 256ull * 4096ull + 1024ull);

    /* Fail-closed tile checks: odd coord, OOB right/bottom, unaligned x (not 4-byte aligned). */
    assert(!garnet_avd_compute_tile_plane_offsets(1920u, 1080u, nv12Total, nv12Base, nv12Pitch,
                                                  false, 513u, 512u, 512u, 512u, tileOff));
    assert(!garnet_avd_compute_tile_plane_offsets(1920u, 1080u, nv12Total, nv12Base, nv12Pitch,
                                                  false, 1536u, 512u, 512u, 512u, tileOff));
    assert(!garnet_avd_compute_tile_plane_offsets(1920u, 1080u, nv12Total, nv12Base, nv12Pitch,
                                                  false, 2u, 0u, 512u, 512u, tileOff));

    struct mock_backend_state m;
    init_mock_state(&m);
    m.allowEncode = true;
    struct garnet_va_gva_backend b = make_mock_backend(&m);
    garnet_va_gva_set_backend(&b);

    uint32_t services[1] = { 0x4005u };
    struct garnet_avd_create_input in = { .selectedIndex = 0, .services = services, .serviceMask = 1u };
    struct garnet_avd_accelerator *accel = NULL;
    struct garnet_avd_driver_capability cap;
    assert(AVD_CreateAVDAccelerator(&accel, &in, &cap) == GARNET_AVD_OK);

    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    /* CreateContexts param0 (engineId/profile mode): 1/2/4 => 8-bit; 3/5 => 10-bit (HEVC ok, H.264 rejected). */
    struct garnet_avd_context_config h264Mode4 = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .param0 = 4u, /* vcn0 engineId */
        .param1 = 0x59a6000u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    struct garnet_avd_context_config hevcMode3 = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .param0 = 3u, /* 10-bit profile mode */
        .param1 = 0x59a6000u,
        .width = 3840u,
        .height = 2160u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB,
        .dstFourCC = GARNET_AVD_FOURCC_X420,
    };
    struct garnet_avd_context_config h264Mode3Bad = h264Mode4;
    h264Mode3Bad.param0 = 3u; /* 10-bit not supported on H.264 */
    const struct garnet_avd_context_config *oneBad[1] = { &h264Mode3Bad };
    void *badH[1] = { NULL };
    struct garnet_avd_context_config_array badArr = { .count = 1u, .items = oneBad, .outHandles = badH };
    struct garnet_avd_create_contexts_io badIo = { .configs = &badArr };
    assert(accel->createMediaContexts(dp, &badIo) == GARNET_AVD_ERR_CONTEXT_FAIL);

    /* Strict codec/DRM allowlist on createMediaContexts: MPEG-2, VC-1, JPEG, VP9, DRM 0x80 rejected. */
    const uint64_t disallowedDec[] = {
        GARNET_AVD_DEC_MPEG2,
        GARNET_AVD_DEC_VC1,
        GARNET_AVD_DEC_JPEG,
        GARNET_AVD_DEC_VP9,
    };
    for (size_t i = 0; i < sizeof(disallowedDec) / sizeof(disallowedDec[0]); ++i) {
        struct garnet_avd_context_config rej = h264Mode4;
        rej.functionBit = disallowedDec[i];
        oneBad[0] = &rej;
        assert(accel->createMediaContexts(dp, &badIo) == GARNET_AVD_ERR_CONTEXT_FAIL);
    }
    struct garnet_avd_context_config drmBad = {
        .domain = GARNET_AVD_DOMAIN_DRM,
        .functionBit = 2ull,
        .width = 1920u,
        .height = 1080u,
    };
    oneBad[0] = &drmBad;
    assert(accel->createMediaContexts(dp, &badIo) == GARNET_AVD_ERR_CONTEXT_FAIL);

    struct garnet_avd_context_config ppCfg = {
        .domain = GARNET_AVD_DOMAIN_POSTPROC,
        .functionBit = GARNET_AVD_PP_OUTPUT,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_NV12,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    struct garnet_avd_context_config h264EncCfg = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_H264,
        .param0 = 4u,
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_NV12,
        .dstFourCC = GARNET_AVD_FOURCC_RAWB,
    };
    struct garnet_avd_context_config hevcEncCfg = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_HEVC,
        .param0 = 5u, /* 10-bit encode mode */
        .width = 1920u,
        .height = 1080u,
        .srcFourCC = GARNET_AVD_FOURCC_X420,
        .dstFourCC = GARNET_AVD_FOURCC_RAWB,
    };
    const struct garnet_avd_context_config *cfgs[5] = {
        &h264Mode4, &hevcMode3, &ppCfg, &h264EncCfg, &hevcEncCfg,
    };
    void *handles[5] = {0};
    struct garnet_avd_context_config_array arr = { .count = 5u, .items = cfgs, .outHandles = handles };
    struct garnet_avd_create_contexts_io cio = { .configs = &arr };
    assert(accel->createMediaContexts(dp, &cio) == GARNET_AVD_OK);

    /* GetFunctionParameter(0x0b) returns exact Navi tile alignment for H.264 and HEVC decode. */
    struct garnet_avd_tile_caps h264Tile;
    memset(&h264Tile, 0, sizeof(h264Tile));
    struct garnet_avd_function_param fp = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = handles[0],
        .paramTag = GARNET_AVD_FPARAM_CAPS,
        .paramData = &h264Tile,
    };
    struct garnet_avd_function_param_list fpl = { .count = 1u, .items = &fp };
    assert(accel->getFunctionParameter(dp, &fpl) == GARNET_AVD_OK);
    assert(h264Tile.tileWidthAlignment == 32u && h264Tile.tileHeightAlignment == 2u &&
           h264Tile.maxCanvasRowBytes == 4096u && h264Tile.minTileWidth == 64u &&
           h264Tile.minTileHeight == 64u && h264Tile.maxTileWidth == 4096u &&
           h264Tile.maxTileHeight == 2304u);

    /* Allocate PRIMARY buffer pool (4 x 16 KiB) for decode/encode round-trips. */
    void *poolPtrs[4] = {0};
    struct garnet_avd_buffer_pool_alloc pAlloc = {
        .poolType = GARNET_AVD_BUFPOOL_PRIMARY,
        .bufferSize = 16384u,
        .bufferCount = 4u,
        .outBufferPtrs = poolPtrs,
    };
    assert(accel->allocateBufferPool(dp, &pAlloc) == GARNET_AVD_OK);

    /* 1. H.264 multi-slice decode round-trip with chainedOutput IOSurfaceRef and picParams. */
    uint8_t h264PicParams[0x840];
    memset(h264PicParams, 0, sizeof(h264PicParams));
    uint32_t wMbsM1 = 119u, hMbsM1 = 67u, frameMbsOnly = 1u;
    memcpy(h264PicParams + GARNET_AVD_H264_PIC_WIDTH_MBS_OFF, &wMbsM1, 4u);
    memcpy(h264PicParams + GARNET_AVD_H264_PIC_HEIGHT_MBS_OFF, &hMbsM1, 4u);
    memcpy(h264PicParams + GARNET_AVD_H264_PIC_FRAME_MBS_OFF, &frameMbsOnly, 4u);

    struct test_h264_dec_fixture h264Fix;
    init_h264_dec_fixture(&h264Fix, GARNET_AVD_BUFPOOL_PRIMARY, 1u, 128u, 400u);
    h264Fix.slices[1].sliceOffset = 528u;
    h264Fix.slices[1].sliceBytes = 600u;
    h264Fix.slicePtrs[1] = &h264Fix.slices[1];
    uint32_t h264Slices = 2u;
    uint32_t h264TileX = 64u, h264TileY = 32u;
    const void *h264PicPtr = h264PicParams;
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_PIC_PARAMS_OFF, &h264PicPtr, sizeof(h264PicPtr));
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_SLICE_COUNT_OFF, &h264Slices, 4u);
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_TILE_X_OFF, &h264TileX, 4u);
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_TILE_Y_OFF, &h264TileY, 4u);

    uint8_t ppParams[0x20];
    memset(ppParams, 0, sizeof(ppParams));
    void *fakeH264Surf = (void *)(uintptr_t)0x12340000ull;
    memcpy(ppParams + GARNET_AVD_PP_OUT_SURFACE_OFF, &fakeH264Surf, sizeof(fakeH264Surf));
    struct garnet_avd_command ppCmd = {
        .domain = GARNET_AVD_DOMAIN_POSTPROC,
        .functionBit = GARNET_AVD_PP_OUTPUT,
        .mediaContext = handles[0],
        .codecParams = ppParams,
    };
    struct garnet_avd_command h264Cmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = handles[0],
        .codecParams = h264Fix.params,
        .chainedOutputCmd = &ppCmd,
    };
    const struct garnet_avd_command *oneCmd[1] = { &h264Cmd };
    void *tok[1] = { NULL };
    struct garnet_avd_command_list cList = { .count = 1u, .items = oneCmd };
    struct garnet_avd_command_token_list tList = { .count = 1u, .tokens = tok };
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastRoute == GARNET_AVD_ROUTE_H264_DECODE && m.lastHasPoolRef &&
           m.lastPoolType == GARNET_AVD_BUFPOOL_PRIMARY && m.lastPoolIndex == 1u &&
           m.lastBitstreamOffset == 128u && m.lastBitstreamBytes == 1000u &&
           m.lastBitstreamData == (const uint8_t *)poolPtrs[1] + 128u &&
           m.lastSliceCount == 2u && m.lastSliceOffsets[0] == 0u && m.lastSliceOffsets[1] == 400u &&
           m.lastOutputSurfaceRef == fakeH264Surf && m.lastTileOffsetX == 64u && m.lastTileOffsetY == 32u &&
           m.lastPicWidth == 1920u && m.lastPicHeight == 1088u);

    struct garnet_avd_command_query q = { .token = tok[0], .waitMode = 1u };
    struct garnet_avd_command_query_list qList = { .count = 1u, .items = &q };
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);
    assert(q.outStatus == GARNET_AVD_CMD_STATUS_COMPLETE);

    /* Bad slicePtrs pointer fails safely with GARNET_AVD_ERR_BAD_PARAM. */
    const void *badPtr = (const void *)0x200u;
    memcpy(h264Fix.params + GARNET_AVD_H264_DEC_SLICE_PTRS_OFF, &badPtr, sizeof(badPtr));
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);

    /* 2. HEVC 10-bit HEIC tile decode round-trip (contiguous 0x328-stride slice array on implicit PRIMARY). */
    uint8_t hevcPicParams[0xe40];
    memset(hevcPicParams, 0, sizeof(hevcPicParams));
    uint32_t hevcW = 512u, hevcH = 512u, hevcBd = 2u;
    memcpy(hevcPicParams + GARNET_AVD_HEVC_PIC_WIDTH_OFF, &hevcW, 4u);
    memcpy(hevcPicParams + GARNET_AVD_HEVC_PIC_HEIGHT_OFF, &hevcH, 4u);
    memcpy(hevcPicParams + GARNET_AVD_HEVC_PIC_BITDEPTH_LUMA_OFF, &hevcBd, 4u);

    uint8_t hevcSlicesBuf[2u * GARNET_AVD_HEVC_SLICE_STRIDE];
    memset(hevcSlicesBuf, 0, sizeof(hevcSlicesBuf));
    uint32_t hevcPoolIdx = 2u;
    uint64_t s0Off = 256ull, s1Off = 768ull;
    uint32_t s0Len = 512u, s1Len = 1024u;
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_POOL_INDEX_OFF, &hevcPoolIdx, 4u);
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_BS_OFFSET_OFF, &s0Off, 8u);
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_BS_BYTES_OFF, &s0Len, 4u);
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_STRIDE + GARNET_AVD_HEVC_SLICE_POOL_INDEX_OFF, &hevcPoolIdx, 4u);
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_STRIDE + GARNET_AVD_HEVC_SLICE_BS_OFFSET_OFF, &s1Off, 8u);
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_STRIDE + GARNET_AVD_HEVC_SLICE_BS_BYTES_OFF, &s1Len, 4u);

    uint8_t hevcParams[0x70];
    memset(hevcParams, 0, sizeof(hevcParams));
    void *fakeHevcSurf = (void *)(uintptr_t)0x56780000ull;
    const void *hevcPicPtr = hevcPicParams;
    const void *hevcSlicesPtr = hevcSlicesBuf;
    uint32_t hevcSliceCount = 2u, heicX = 512u, heicY = 1024u;
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_OUT_SURFACE_OFF, &fakeHevcSurf, sizeof(fakeHevcSurf));
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_PIC_PARAMS_OFF, &hevcPicPtr, sizeof(hevcPicPtr));
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_SLICE_COUNT_OFF, &hevcSliceCount, 4u);
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_SLICES_PTR_OFF, &hevcSlicesPtr, sizeof(hevcSlicesPtr));
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_TILE_X_OFF, &heicX, 4u);
    memcpy(hevcParams + GARNET_AVD_HEVC_DEC_TILE_Y_OFF, &heicY, 4u);

    struct garnet_avd_command hevcCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_HEVC,
        .mediaContext = handles[1],
        .codecParams = hevcParams,
    };
    oneCmd[0] = &hevcCmd;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastRoute == GARNET_AVD_ROUTE_HEVC_DECODE && m.lastHasPoolRef &&
           m.lastPoolType == GARNET_AVD_BUFPOOL_PRIMARY && m.lastPoolIndex == 2u &&
           m.lastBitstreamOffset == 256u && m.lastBitstreamBytes == 1536u &&
           m.lastBitstreamData == (const uint8_t *)poolPtrs[2] + 256u &&
           m.lastSliceCount == 2u && m.lastSliceOffsets[0] == 0u && m.lastSliceOffsets[1] == 512u &&
           m.lastOutputSurfaceRef == fakeHevcSurf && m.lastTileOffsetX == 512u && m.lastTileOffsetY == 1024u &&
           m.lastPicWidth == 512u && m.lastPicHeight == 512u);
    q.token = tok[0];
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);

    /* Mixed poolIndex across HEVC slices fails closed with GARNET_AVD_ERR_BAD_PARAM. */
    uint32_t mismatchIdx = 3u;
    memcpy(hevcSlicesBuf + GARNET_AVD_HEVC_SLICE_STRIDE + GARNET_AVD_HEVC_SLICE_POOL_INDEX_OFF, &mismatchIdx, 4u);
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);

    /* 3. H.264 encode (+0x00/+0x04/+0x20/+0x330) and HEVC encode (+0x10/+0x398/+0x39c/+0x3b8) round-trips. */
    uint8_t h264EncParams[0x340];
    uint8_t h264Feedback[0x80];
    memset(h264EncParams, 0, sizeof(h264EncParams));
    memset(h264Feedback, 0, sizeof(h264Feedback));
    uint32_t encPoolType = GARNET_AVD_BUFPOOL_PRIMARY, encPoolIdx = 0u;
    void *fakeEncInSurf = (void *)(uintptr_t)0x9abc0000ull;
    void *fbPtr = h264Feedback;
    memcpy(h264EncParams + GARNET_AVD_H264_ENC_POOL_TYPE_OFF, &encPoolType, 4u);
    memcpy(h264EncParams + GARNET_AVD_H264_ENC_POOL_INDEX_OFF, &encPoolIdx, 4u);
    memcpy(h264EncParams + GARNET_AVD_H264_ENC_IN_SURFACE_OFF, &fakeEncInSurf, sizeof(fakeEncInSurf));
    memcpy(h264EncParams + GARNET_AVD_H264_ENC_FEEDBACK_PTR_OFF, &fbPtr, sizeof(fbPtr));
    struct garnet_avd_command h264EncCmd = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_H264,
        .mediaContext = handles[3],
        .codecParams = h264EncParams,
    };
    oneCmd[0] = &h264EncCmd;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastRoute == GARNET_AVD_ROUTE_H264_ENCODE &&
           m.lastInputSurfaceRef == fakeEncInSurf &&
           m.lastEncodeOutData == poolPtrs[0] && m.lastEncodeOutCapacity == 16384u &&
           m.lastEncodeOutBytesDst == (uint32_t *)(h264EncParams + GARNET_AVD_H264_ENC_OUT_BYTES_OFF) &&
           m.lastEncodeFeedbackBitsDst == (uint32_t *)(h264Feedback + GARNET_AVD_H264_ENC_FEEDBACK_BITS_OFF));
    q.token = tok[0];
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);

    uint8_t hevcEncParams[0x3c8];
    uint8_t hevcFeedback[0x80];
    memset(hevcEncParams, 0, sizeof(hevcEncParams));
    memset(hevcFeedback, 0, sizeof(hevcFeedback));
    encPoolIdx = 3u;
    void *hevcFbPtr = hevcFeedback;
    memcpy(hevcEncParams + GARNET_AVD_HEVC_ENC_IN_SURFACE_OFF, &fakeEncInSurf, sizeof(fakeEncInSurf));
    memcpy(hevcEncParams + GARNET_AVD_HEVC_ENC_POOL_TYPE_OFF, &encPoolType, 4u);
    memcpy(hevcEncParams + GARNET_AVD_HEVC_ENC_POOL_INDEX_OFF, &encPoolIdx, 4u);
    memcpy(hevcEncParams + GARNET_AVD_HEVC_ENC_FEEDBACK_PTR_OFF, &hevcFbPtr, sizeof(hevcFbPtr));
    struct garnet_avd_command hevcEncCmd = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_HEVC,
        .mediaContext = handles[4],
        .codecParams = hevcEncParams,
    };
    oneCmd[0] = &hevcEncCmd;
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_OK);
    assert(m.lastRoute == GARNET_AVD_ROUTE_HEVC_ENCODE &&
           m.lastInputSurfaceRef == fakeEncInSurf &&
           m.lastPoolType == GARNET_AVD_BUFPOOL_PRIMARY && m.lastPoolIndex == 3u &&
           m.lastEncodeOutData == poolPtrs[3] && m.lastEncodeOutCapacity == 16384u &&
           m.lastEncodeFeedbackBitsDst == (uint32_t *)(hevcFeedback + GARNET_AVD_HEVC_ENC_FEEDBACK_BITS_OFF));
    q.token = tok[0];
    assert(accel->queryCommandCompletion(dp, &qList) == GARNET_AVD_OK);

    /* Bad feedbackOut pointer on encode fails safely with GARNET_AVD_ERR_BAD_PARAM. */
    memcpy(hevcEncParams + GARNET_AVD_HEVC_ENC_FEEDBACK_PTR_OFF, &badPtr, sizeof(badPtr));
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_BAD_PARAM);

    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 1);
    garnet_va_gva_set_backend(NULL);
}

struct safe_write_hook_state {
    const void *blockedDst;
    int calls;
};

static bool test_safe_write_hook(void *userCtx, void *dst, const void *src, size_t len) {
    struct safe_write_hook_state *st = (struct safe_write_hook_state *)userCtx;
    st->calls++;
    if (dst == st->blockedDst) return false;
    memcpy(dst, src, len);
    return true;
}

static void test_safe_write_bad_pointers(void) {
    uint32_t out = 0u;
    const uint32_t val = 0x12345678u;

    assert(garnet_avd_safe_write(&out, &val, sizeof(val)));
    assert(out == val);
    assert(garnet_avd_safe_write(&out, &val, 0u));

    /* Reject null, low-page, address-wrap, and oversized writes cleanly. */
    assert(!garnet_avd_safe_write(NULL, &val, sizeof(val)));
    assert(!garnet_avd_safe_write(&out, NULL, sizeof(val)));
    assert(!garnet_avd_safe_write((void *)(uintptr_t)0x100u, &val, sizeof(val)));
    assert(!garnet_avd_safe_write((void *)(uintptr_t)(UINTPTR_MAX - 1u), &val, sizeof(val)));
    assert(!garnet_avd_safe_write(&out, &val, (size_t)GARNET_AVD_SAFE_READ_MAX_BYTES + 1u));

    /* Simulated dropped encode completion buffer: hook rejects write without corrupting memory. */
    uint32_t staleTarget = 0xDEADBEEFu;
    uint32_t liveTarget = 0u;
    struct safe_write_hook_state hookState = { .blockedDst = &staleTarget, .calls = 0 };
    garnet_va_gva_set_safe_write_hook(test_safe_write_hook, &hookState);
    assert(!garnet_avd_safe_write(&staleTarget, &val, sizeof(val)));
    assert(staleTarget == 0xDEADBEEFu);
    assert(garnet_avd_safe_write(&liveTarget, &val, sizeof(val)));
    assert(liveTarget == val);
    assert(hookState.calls == 2);
    garnet_va_gva_set_safe_write_hook(NULL, NULL);
}

struct rollback_mock_state {
    int openCalls;
    int closeCalls;
    int submitCalls;
    int failOnSubmitCall;
    int releaseFenceCalls;
    uint64_t releasedFences[16];
    uint64_t nextFence;
};

static bool rb_probe(void *u, uint32_t svc, struct garnet_gva_probe_state *st, uint32_t *rid, bool *enc) {
    (void)u; (void)svc;
    *st = make_valid_probe();
    *rid = GARNET_AVD_RENDERER_ID_AMD;
    *enc = true;
    return true;
}
static int32_t rb_open(void *u, uint32_t svc, void **outDev) {
    (void)svc;
    struct rollback_mock_state *m = (struct rollback_mock_state *)u;
    m->openCalls++;
    *outDev = m;
    return GARNET_AVD_OK;
}
static void rb_close(void *u, void *dev) {
    (void)dev;
    struct rollback_mock_state *m = (struct rollback_mock_state *)u;
    m->closeCalls++;
}
static int32_t rb_create_ctx(void *u, void *dev, const struct garnet_va_gva_context_desc *d, void **outCtx) {
    (void)u; (void)dev; (void)d;
    *outCtx = (void *)(uintptr_t)0x5555u;
    return GARNET_AVD_OK;
}
static void rb_destroy_ctx(void *u, void *dev, void *ctx) { (void)u; (void)dev; (void)ctx; }
static int32_t rb_submit(void *u, void *dev, const struct garnet_va_gva_submit_desc *d, uint64_t *outFence) {
    (void)dev; (void)d;
    struct rollback_mock_state *m = (struct rollback_mock_state *)u;
    m->submitCalls++;
    if (m->failOnSubmitCall > 0 && m->submitCalls == m->failOnSubmitCall) {
        return GARNET_AVD_ERR_CONTEXT_FAIL;
    }
    *outFence = ++m->nextFence;
    return GARNET_AVD_OK;
}
static int32_t rb_query(void *u, void *dev, uint64_t f, bool w, uint32_t *st) {
    (void)u; (void)dev; (void)f; (void)w;
    *st = GARNET_AVD_CMD_STATUS_COMPLETE;
    return GARNET_AVD_OK;
}
static void rb_release_fence(void *u, void *dev, uint64_t f) {
    (void)dev;
    struct rollback_mock_state *m = (struct rollback_mock_state *)u;
    if (m->releaseFenceCalls < 16) {
        m->releasedFences[m->releaseFenceCalls] = f;
    }
    m->releaseFenceCalls++;
}

static void test_batch_rollback_release_fence_and_encode_formats(void) {
    struct rollback_mock_state m;
    memset(&m, 0, sizeof(m));
    m.failOnSubmitCall = 2;

    struct garnet_va_gva_backend b = {
        .userCtx = &m,
        .probe = rb_probe,
        .open_device = rb_open,
        .close_device = rb_close,
        .create_context = rb_create_ctx,
        .destroy_context = rb_destroy_ctx,
        .submit_command = rb_submit,
        .query_fence = rb_query,
        .release_fence = rb_release_fence,
    };
    garnet_va_gva_set_backend(&b);

    struct garnet_avd_accelerator *accel = NULL;
    const uint32_t svcs[1] = { 1u };
    struct garnet_avd_create_input cin;
    memset(&cin, 0, sizeof(cin));
    cin.selectedIndex = 0;
    cin.services = svcs;
    cin.serviceMask = 1u;
    struct garnet_avd_driver_capability cap;
    memset(&cap, 0, sizeof(cap));
    assert(AVD_CreateAVDAccelerator(&accel, &cin, &cap) == GARNET_AVD_OK);

    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .flags = 0u, .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    struct garnet_avd_context_config ppCfg = {
        .domain = GARNET_AVD_DOMAIN_POSTPROC,
        .functionBit = GARNET_AVD_PP_OUTPUT,
        .width = 640u,
        .height = 360u,
        .srcFourCC = GARNET_AVD_FOURCC_NV12,
        .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *cfgs[1] = { &ppCfg };
    void *handles[1] = { NULL };
    struct garnet_avd_context_config_array arr = { .count = 1u, .items = cfgs, .outHandles = handles };
    struct garnet_avd_create_contexts_io cio = { .configs = &arr, .outCapsTable = NULL };
    assert(accel->createMediaContexts(dp, &cio) == GARNET_AVD_OK);
    assert(cio.outCapsTable != NULL);

    /* Verify AppleGVA encode caps advertise 420f and 10-bit x420/xf20 alongside 420v. */
    bool foundH264Enc = false, foundHevcEnc = false;
    for (uint32_t i = 0u; i < cio.outCapsTable->functionCount; ++i) {
        const struct garnet_avd_media_function_cap *fc = cio.outCapsTable->functions[i];
        if (fc->domain == GARNET_AVD_DOMAIN_ENCODE && fc->functionBit == GARNET_AVD_ENC_H264) {
            foundH264Enc = true;
            assert(fc->inputFormatCount == 2u);
            assert(fc->inputs[0].fourcc == GARNET_AVD_FOURCC_NV12);
            assert(fc->inputs[1].fourcc == GARNET_AVD_FOURCC_420F);
        } else if (fc->domain == GARNET_AVD_DOMAIN_ENCODE && fc->functionBit == GARNET_AVD_ENC_HEVC) {
            foundHevcEnc = true;
            assert(fc->inputFormatCount == 4u);
            assert(fc->inputs[0].fourcc == GARNET_AVD_FOURCC_NV12);
            assert(fc->inputs[1].fourcc == GARNET_AVD_FOURCC_420F);
            assert(fc->inputs[2].fourcc == GARNET_AVD_FOURCC_X420);
            assert(fc->inputs[3].fourcc == GARNET_AVD_FOURCC_XF20);
        }
    }
    assert(foundH264Enc && foundHevcEnc);

    /* Mid-batch failure on command 1 must roll back command 0's token, release its backend fence, and unpin device. */
    struct garnet_avd_command cmd0 = { .domain = GARNET_AVD_DOMAIN_POSTPROC, .functionBit = GARNET_AVD_PP_OUTPUT, .mediaContext = handles[0] };
    struct garnet_avd_command cmd1 = { .domain = GARNET_AVD_DOMAIN_POSTPROC, .functionBit = GARNET_AVD_PP_OUTPUT, .mediaContext = handles[0] };
    const struct garnet_avd_command *items[2] = { &cmd0, &cmd1 };
    void *toks[2] = { (void *)0x1, (void *)0x2 };
    struct garnet_avd_command_list cl = { .count = 2u, .items = items };
    struct garnet_avd_command_token_list tl = { .count = 2u, .tokens = toks };
    assert(accel->scheduleCommands(dp, &cl, &tl) == GARNET_AVD_ERR_CONTEXT_FAIL);
    assert(toks[0] == NULL && toks[1] == NULL);
    assert(m.releaseFenceCalls == 1 && m.releasedFences[0] == 1ull);

    /* Unqueried active tokens must invoke release_fence during avd_destroy_data_path. */
    m.failOnSubmitCall = 0;
    assert(accel->scheduleCommands(dp, &cl, &tl) == GARNET_AVD_OK);
    assert(toks[0] != NULL && toks[1] != NULL);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(m.releaseFenceCalls == 3);
    assert(m.releasedFences[1] == 2ull && m.releasedFences[2] == 3ull);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 1);
    garnet_va_gva_set_backend(NULL);
}

/* ---------- Direct Native VCN 5.0 Primary + Automatic Vulkan Fallback Integration ---------- */

struct gva_vcn5_mock_bo {
    uint32_t handle;
    uint64_t gpu_va;
    uint8_t *buf;
    size_t size;
    bool mapped_cpu;
    bool mapped_va;
};

struct gva_vcn5_mock {
    pthread_mutex_t lock;
    uint32_t abiMajor;
    uint32_t infoFlags;
    uint32_t videoFlags;
    uint32_t nextHandle;
    uint64_t nextSeq;
    uint32_t openCalls;
    uint32_t closeCalls;
    uint32_t submitCalls;
    uint32_t validIbs;
    uint32_t waitCalls;
    uint32_t failSubmitAt;
    uint32_t timeoutWaitAt;
    uint32_t liveHandles;
    uint32_t liveBos;
    uint32_t liveCtxs;
    struct gva_vcn5_mock_bo bos[512];
    uint32_t boCount;
};

static void gva_vcn5_mock_init(struct gva_vcn5_mock *m) {
    memset(m, 0, sizeof(*m));
    pthread_mutex_init(&m->lock, NULL);
    m->abiMajor = GARNET_NATIVE_ABI_VERSION;
    m->infoFlags = GM_GRNT_INFO_FLAG_VIDEO | GM_GRNT_INFO_FLAG_READY |
                   RDNA4N_CAP_VCN_UNIFIED | RDNA4N_CAP_VCN5_MULTI_SUBMIT;
    m->videoFlags = RDNA4N_VIDEO_DECODE | RDNA4N_VIDEO_ENCODE | RDNA4N_VIDEO_MULTI_SUBMIT;
    m->nextHandle = 1u;
}

static void gva_vcn5_mock_assert_clean(const struct gva_vcn5_mock *m) {
    assert(m->liveHandles == 0u);
    assert(m->liveBos == 0u);
    assert(m->liveCtxs == 0u);
    assert(m->openCalls == m->closeCalls);
}

static void gva_vcn5_mock_destroy(struct gva_vcn5_mock *m) {
    assert(m->liveHandles == 0u);
    assert(m->liveCtxs == 0u);
    assert(m->openCalls == m->closeCalls);
    /* Free any host-side buffers of BOs intentionally quarantined after timeout wedge. */
    for (uint32_t i = 0u; i < m->boCount; ++i) {
        if (m->bos[i].buf) {
            free(m->bos[i].buf);
            m->bos[i].buf = NULL;
        }
    }
    pthread_mutex_destroy(&m->lock);
}

static struct gva_vcn5_mock_bo *gva_vcn5_find_bo(struct gva_vcn5_mock *m, uint32_t h) {
    for (uint32_t i = 0u; i < m->boCount; ++i) {
        if (m->bos[i].handle == h) return &m->bos[i];
    }
    return NULL;
}

static struct gva_vcn5_mock_bo *gva_vcn5_find_bo_by_va(struct gva_vcn5_mock *m, uint64_t va) {
    for (uint32_t i = 0u; i < m->boCount; ++i) {
        if (m->bos[i].handle != 0u && m->bos[i].mapped_va &&
            va >= m->bos[i].gpu_va && va < m->bos[i].gpu_va + m->bos[i].size) {
            return &m->bos[i];
        }
    }
    return NULL;
}

static int32_t gva_vcn5_open(void *u, const char *svc, uint64_t *outConn) {
    (void)svc;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    pthread_mutex_lock(&m->lock);
    m->openCalls++;
    m->liveHandles++;
    *outConn = 0xA000ull + m->openCalls;
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static void gva_vcn5_close(void *u, uint64_t conn) {
    (void)conn;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    pthread_mutex_lock(&m->lock);
    assert(m->liveHandles > 0u);
    m->liveHandles--;
    m->closeCalls++;
    pthread_mutex_unlock(&m->lock);
}

static int32_t gva_vcn5_hello(void *u, uint64_t conn, uint64_t reqAbi, uint64_t flags, uint64_t out4[4]) {
    (void)conn; (void)flags;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    if (reqAbi != m->abiMajor) return -1;
    out4[0] = (uint64_t)m->abiMajor | ((uint64_t)GARNET_NATIVE_ABI_MINOR << 16);
    out4[1] = 1ull;
    out4[2] = RDNA4N_MAX_IBS;
    out4[3] = 8ull;
    return 0;
}

static int32_t gva_vcn5_qinfo(void *u, uint64_t conn, struct rdna4n_info *out) {
    (void)conn;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    memset(out, 0, sizeof(*out));
    out->abi_version = m->abiMajor;
    out->flags = m->infoFlags;
    out->va_low_first = 0x100000000ull;
    out->va_low_last = 0x00007FFFFFFFFFFFull;
    out->max_bos = RDNA4N_MAX_BOS;
    out->max_ibs = RDNA4N_MAX_IBS;
    out->reserved[2] = GARNET_NATIVE_ABI_MINOR;
    out->reserved[RDNA4N_INFO_R_BUDGET_FLAGS] = RDNA4N_BUDGET_VALID | RDNA4N_BUDGET_APP;
    return 0;
}

static int32_t gva_vcn5_qvideo(void *u, uint64_t conn, struct rdna4n_video_info *out) {
    (void)conn;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    memset(out, 0, sizeof(*out));
    out->vcn_ip_version = 0x00050000u;
    out->vcn_num_instances = 1u;
    out->vcn_flags = m->videoFlags;
    return 0;
}

static int32_t gva_vcn5_bo_create(void *u, uint64_t conn, const struct rdna4n_gem_create_in *in,
                                  uint64_t out4[4]) {
    (void)conn;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    pthread_mutex_lock(&m->lock);
    assert(m->boCount < 512u);
    struct gva_vcn5_mock_bo *b = &m->bos[m->boCount++];
    memset(b, 0, sizeof(*b));
    b->handle = m->nextHandle++;
    b->size = (size_t)in->bo_size;
    b->buf = (uint8_t *)calloc(1u, b->size ? b->size : 4096u);
    assert(b->buf != NULL);
    m->liveBos++;
    out4[0] = b->handle;
    out4[1] = in->bo_size;
    out4[2] = RDNA4N_GEM_DOMAIN_GTT;
    out4[3] = RDNA4N_PLACED_CPU_MAPPABLE | RDNA4N_PLACED_ZEROED;
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static int32_t gva_vcn5_bo_map(void *u, uint64_t conn, uint32_t bh, uint64_t size, void **outPtr) {
    (void)conn; (void)size;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    pthread_mutex_lock(&m->lock);
    struct gva_vcn5_mock_bo *b = gva_vcn5_find_bo(m, bh);
    assert(b != NULL);
    b->mapped_cpu = true;
    *outPtr = b->buf;
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static void gva_vcn5_bo_unmap(void *u, uint64_t conn, uint32_t bh, void *ptr, uint64_t size) {
    (void)conn; (void)ptr; (void)size;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    pthread_mutex_lock(&m->lock);
    struct gva_vcn5_mock_bo *b = gva_vcn5_find_bo(m, bh);
    if (b) b->mapped_cpu = false;
    pthread_mutex_unlock(&m->lock);
}

static int32_t gva_vcn5_bo_free(void *u, uint64_t conn, uint32_t bh) {
    (void)conn;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    pthread_mutex_lock(&m->lock);
    struct gva_vcn5_mock_bo *b = gva_vcn5_find_bo(m, bh);
    assert(b != NULL);
    free(b->buf);
    b->buf = NULL;
    b->handle = 0u;
    b->mapped_va = false;
    assert(m->liveBos > 0u);
    m->liveBos--;
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static int32_t gva_vcn5_gem_va(void *u, uint64_t conn, const struct rdna4n_gem_va *in) {
    (void)conn;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    pthread_mutex_lock(&m->lock);
    struct gva_vcn5_mock_bo *b = gva_vcn5_find_bo(m, in->handle);
    assert(b != NULL);
    if (in->operation == RDNA4N_VA_OP_MAP) {
        b->gpu_va = in->va_address;
        b->mapped_va = true;
    } else if (in->operation == RDNA4N_VA_OP_UNMAP) {
        b->mapped_va = false;
    }
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static int32_t gva_vcn5_ctx_op(void *u, uint64_t conn, const struct rdna4n_ctx *in, struct rdna4n_ctx *out) {
    (void)conn;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    pthread_mutex_lock(&m->lock);
    *out = *in;
    if (in->op == RDNA4N_CTX_OP_ALLOC) {
        m->liveCtxs++;
        /* Match kernel n1c_ctx() (garnet_session_vm.cpp:1418): ID returned in out->op, ctx_id == 0! */
        out->op = m->liveCtxs;
        out->ctx_id = 0u;
    } else if (in->op == RDNA4N_CTX_OP_FREE) {
        assert(in->ctx_id != 0u && m->liveCtxs > 0u);
        m->liveCtxs--;
    }
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static int32_t gva_vcn5_submit(void *u, uint64_t conn, const void *csBuf, uint32_t csBytes, uint64_t *outSeq) {
    (void)conn;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    pthread_mutex_lock(&m->lock);
    m->submitCalls++;
    assert(csBytes >= sizeof(struct rdna4n_cs_in) + sizeof(struct rdna4n_cs_ib));
    const struct rdna4n_cs_in *in = (const struct rdna4n_cs_in *)csBuf;
    const struct rdna4n_cs_ib *ib = (const struct rdna4n_cs_ib *)((const uint8_t *)csBuf + sizeof(*in));
    assert(in->abi == GARNET_NATIVE_ABI_VERSION);
    assert(in->flags == 0u);
    assert(in->num_ibs == 1u);
    assert(ib->ip_type == RDNA4N_HW_IP_VCN_UNIFIED);
    struct gva_vcn5_mock_bo *ibBo = gva_vcn5_find_bo_by_va(m, ib->va_start);
    assert(ibBo != NULL);
    const uint32_t *words = (const uint32_t *)(ibBo->buf + (ib->va_start - ibBo->gpu_va));
    assert(garnet_vcn_validate_rb_cmd_buf(words, ib->ib_bytes / 4u));
    m->validIbs++;
    if (m->failSubmitAt > 0u && m->submitCalls == m->failSubmitAt) {
        pthread_mutex_unlock(&m->lock);
        return -1;
    }
    *outSeq = ++m->nextSeq;
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static int32_t gva_vcn5_wait(void *u, uint64_t conn, uint64_t seq, uint64_t timeoutNs,
                             uint64_t flags, uint64_t out3[3]) {
    (void)conn; (void)timeoutNs; (void)flags;
    struct gva_vcn5_mock *m = (struct gva_vcn5_mock *)u;
    pthread_mutex_lock(&m->lock);
    m->waitCalls++;
    if (m->timeoutWaitAt > 0u && m->waitCalls == m->timeoutWaitAt) {
        out3[0] = 1ull;
        out3[1] = 0ull;
        out3[2] = m->nextSeq;
        pthread_mutex_unlock(&m->lock);
        return 0;
    }
    out3[0] = 0ull;
    out3[1] = seq;
    out3[2] = m->nextSeq;
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static struct garnet_vcn5_transport make_gva_vcn5_transport(struct gva_vcn5_mock *m) {
    struct garnet_vcn5_transport t = {
        .user_ctx = m,
        .open_session = gva_vcn5_open,
        .close_session = gva_vcn5_close,
        .hello = gva_vcn5_hello,
        .query_info = gva_vcn5_qinfo,
        .query_video = gva_vcn5_qvideo,
        .bo_create = gva_vcn5_bo_create,
        .bo_map = gva_vcn5_bo_map,
        .bo_unmap = gva_vcn5_bo_unmap,
        .bo_free = gva_vcn5_bo_free,
        .gem_va = gva_vcn5_gem_va,
        .ctx_op = gva_vcn5_ctx_op,
        .submit = gva_vcn5_submit,
        .wait_seq = gva_vcn5_wait,
    };
    return t;
}

static const uint8_t kGvaH264Sps[] = {
    0x67, 0x64, 0x00, 0x0d, 0xac, 0xd9, 0x41, 0x41, 0x9f, 0x9f, 0x01, 0x10, 0x00,
    0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x42, 0x99, 0x60
};
static const uint8_t kGvaH264Pps[] = { 0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0 };
static const uint8_t kGvaH264IdrAnnexB[] = {
    0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x27, 0xff, 0xfe, 0xf5,
    0xb1, 0x7c, 0x0a, 0x6a, 0xe9, 0xea, 0x8a, 0x0c, 0xe8, 0x32, 0x2e, 0xe1,
    0x97, 0x24, 0xc9, 0xae, 0xb6, 0x22, 0xe2, 0x6d, 0x00, 0xc0, 0x00, 0x45,
    0xc7, 0x37, 0x2a, 0x58, 0xa1, 0x9a, 0x85, 0x36, 0xa8, 0x05, 0xc4, 0x00,
    0x00, 0xc5, 0x8a, 0xe0, 0x09, 0x5c, 0x16, 0x52, 0x08, 0x0e, 0xc9
};

struct gva_hybrid_ctx {
    enum garnet_avd_route route;
    uint32_t width;
    uint32_t height;
    struct garnet_vcn5_session *nativeSess;
    struct garnet_vt_h264_parameters h264Params;
    struct garnet_vt_h264_dpb h264Dpb;
    bool hasH264Params;
    bool nativeActive;
    enum garnet_vcn5_fallback_reason fallbackReason;
};

struct gva_hybrid_state {
    struct gva_vcn5_mock *grnt;
    uint32_t probeAbiMajor;
    uint32_t probeAbiMinor;
    uint32_t nativeSubmits;
    uint32_t vkFallbackSubmits;
    uint64_t nextVkFence;
    enum garnet_vcn5_fallback_reason lastFallbackReason;
    struct gva_hybrid_ctx *lastCtx;
};

static bool hybrid_probe(void *u, uint32_t svc, struct garnet_gva_probe_state *st,
                         uint32_t *rid, bool *enc) {
    (void)svc;
    struct gva_hybrid_state *s = (struct gva_hybrid_state *)u;
    *st = make_valid_probe();
    st->abiMajor = s->probeAbiMajor;
    st->abiMinor = s->probeAbiMinor;
    st->infoFlags = s->grnt->infoFlags;
    *rid = GARNET_AVD_RENDERER_ID_AMD;
    *enc = true;
    return true;
}

static int32_t hybrid_open(void *u, uint32_t svc, void **outDev) {
    (void)svc;
    *outDev = u;
    return GARNET_AVD_OK;
}

static void hybrid_close(void *u, void *dev) { (void)u; (void)dev; }

static int32_t hybrid_create_ctx(void *u, void *dev, const struct garnet_va_gva_context_desc *d,
                                 void **outCtx) {
    (void)dev;
    struct gva_hybrid_state *s = (struct gva_hybrid_state *)u;
    struct gva_hybrid_ctx *c = (struct gva_hybrid_ctx *)calloc(1u, sizeof(*c));
    assert(c != NULL);
    c->route = d->route;
    c->width = d->width;
    c->height = d->height;
    struct garnet_vcn5_profile_desc prof;
    memset(&prof, 0, sizeof(prof));
    prof.width = d->width;
    prof.height = d->height;
    prof.bit_depth = d->bitDepth ? d->bitDepth : 8u;
    if (d->route == GARNET_AVD_ROUTE_H264_DECODE) {
        prof.codec = GARNET_VCN5_CODEC_H264; prof.direction = GARNET_VCN5_DIR_DECODE;
        assert(garnet_vt_h264_parameters_init(&c->h264Params, kGvaH264Sps, sizeof(kGvaH264Sps),
                                              kGvaH264Pps, sizeof(kGvaH264Pps)) == VK_SUCCESS);
        c->hasH264Params = true;
    } else if (d->route == GARNET_AVD_ROUTE_HEVC_DECODE) {
        prof.codec = GARNET_VCN5_CODEC_HEVC; prof.direction = GARNET_VCN5_DIR_DECODE;
    } else if (d->route == GARNET_AVD_ROUTE_H264_ENCODE) {
        prof.codec = GARNET_VCN5_CODEC_H264; prof.direction = GARNET_VCN5_DIR_ENCODE;
    } else if (d->route == GARNET_AVD_ROUTE_HEVC_ENCODE) {
        prof.codec = GARNET_VCN5_CODEC_HEVC; prof.direction = GARNET_VCN5_DIR_ENCODE;
    }
    enum garnet_vcn5_fallback_reason fb = GARNET_VCN5_FALLBACK_NONE;
    if (garnet_vcn5_session_open(&prof, NULL, &c->nativeSess, &fb) == GARNET_VCN5_OK) {
        c->nativeActive = true;
        c->fallbackReason = GARNET_VCN5_FALLBACK_NONE;
    } else {
        c->nativeActive = false;
        c->fallbackReason = fb;
        s->lastFallbackReason = fb;
    }
    s->lastCtx = c;
    *outCtx = c;
    return GARNET_AVD_OK;
}

static void hybrid_destroy_ctx(void *u, void *dev, void *ctx) {
    (void)u; (void)dev;
    struct gva_hybrid_ctx *c = (struct gva_hybrid_ctx *)ctx;
    if (c->nativeSess) {
        garnet_vcn5_session_close(c->nativeSess);
        c->nativeSess = NULL;
    }
    free(c);
}

static int32_t hybrid_submit(void *u, void *dev, const struct garnet_va_gva_submit_desc *d,
                             uint64_t *outFence) {
    (void)dev;
    struct gva_hybrid_state *s = (struct gva_hybrid_state *)u;
    struct gva_hybrid_ctx *c = (struct gva_hybrid_ctx *)d->backendContext;
    if (c->nativeActive && c->nativeSess) {
        uint64_t jobId = 0ull;
        enum garnet_vcn5_status st = GARNET_VCN5_ERR_SUBMIT;
        if (c->route == GARNET_AVD_ROUTE_H264_DECODE || c->route == GARNET_AVD_ROUTE_HEVC_DECODE) {
            struct garnet_vcn5_decode_job ds;
            memset(&ds, 0, sizeof(ds));
            ds.bitstream = d->bitstreamData ? (const uint8_t *)d->bitstreamData : kGvaH264IdrAnnexB;
            ds.bitstream_bytes = d->bitstreamBytes ? d->bitstreamBytes : sizeof(kGvaH264IdrAnnexB);
            ds.width = c->width;
            ds.height = c->height;
            ds.y_pitch = 768u;
            ds.uv_pitch = 768u;
            ds.chroma_offset = 768u * c->height;
            ds.is_idr = true;
            if (c->hasH264Params) {
                ds.h264_params = &c->h264Params;
                ds.h264_dpb = &c->h264Dpb;
            }
            st = garnet_vcn5_session_submit_decode(c->nativeSess, &ds, &jobId);
        } else {
            static uint8_t kEncY[768u * 360u];
            static uint8_t kEncUV[768u * 180u];
            struct garnet_vcn5_encode_job es;
            memset(&es, 0, sizeof(es));
            es.input_luma = kEncY;
            es.input_luma_bytes = sizeof(kEncY);
            es.input_chroma = kEncUV;
            es.input_chroma_bytes = sizeof(kEncUV);
            es.luma_pitch = 768u;
            es.chroma_pitch = 384u;
            es.force_keyframe = true;
            es.qp = 26;
            st = garnet_vcn5_session_submit_encode(c->nativeSess, &es, &jobId);
        }
        if (st == GARNET_VCN5_OK) {
            s->nativeSubmits++;
            *outFence = (1ull << 63) | jobId;
            return GARNET_AVD_OK;
        }
        /* Fail-closed automatic teardown & latch fallback to Vulkan Video. */
        garnet_vcn5_session_close(c->nativeSess);
        c->nativeSess = NULL;
        c->nativeActive = false;
        c->fallbackReason = GARNET_VCN5_FALLBACK_SUBMIT_ERROR;
        s->lastFallbackReason = c->fallbackReason;
    }
    s->vkFallbackSubmits++;
    *outFence = ++s->nextVkFence;
    return GARNET_AVD_OK;
}

static int32_t hybrid_query(void *u, void *dev, uint64_t fence, bool wait, uint32_t *outStatus) {
    (void)dev;
    struct gva_hybrid_state *s = (struct gva_hybrid_state *)u;
    if ((fence & (1ull << 63)) != 0ull) {
        const uint64_t jobId = fence & ~(1ull << 63);
        struct gva_hybrid_ctx *c = s->lastCtx;
        if (c && c->nativeActive && c->nativeSess) {
            bool done = false;
            const enum garnet_vcn5_status st =
                garnet_vcn5_session_query_fence(c->nativeSess, jobId, wait, wait ? 1000000ull : 0ull, &done, NULL);
            if (st == GARNET_VCN5_OK && done) {
                *outStatus = GARNET_AVD_CMD_STATUS_COMPLETE;
                return GARNET_AVD_OK;
            }
            /* Timeout/wait error -> tear down native cleanly and latch fallback. */
            garnet_vcn5_session_close(c->nativeSess);
            c->nativeSess = NULL;
            c->nativeActive = false;
            c->fallbackReason = (st == GARNET_VCN5_ERR_TIMEOUT)
                ? GARNET_VCN5_FALLBACK_TIMEOUT : GARNET_VCN5_FALLBACK_WAIT_ERROR;
            s->lastFallbackReason = c->fallbackReason;
            *outStatus = GARNET_AVD_CMD_STATUS_FAILED;
            return GARNET_AVD_OK;
        }
    }
    *outStatus = GARNET_AVD_CMD_STATUS_COMPLETE;
    return GARNET_AVD_OK;
}

static uint32_t gva_query_one_token(struct garnet_avd_accelerator *accel,
                                    struct garnet_avd_data_path *dp,
                                    void *token) {
    struct garnet_avd_command_query q = { .token = token, .waitMode = 1u };
    struct garnet_avd_command_query_list ql = { .count = 1u, .items = &q };
    assert(accel->queryCommandCompletion(dp, &ql) == GARNET_AVD_OK);
    return q.outStatus;
}

static void test_vcn5_native_primary_and_fallback(void) {
    struct gva_vcn5_mock gm;
    gva_vcn5_mock_init(&gm);
    const struct garnet_vcn5_transport xport = make_gva_vcn5_transport(&gm);
    garnet_vcn5_set_transport(&xport);

    struct gva_hybrid_state hs;
    memset(&hs, 0, sizeof(hs));
    hs.grnt = &gm;
    hs.probeAbiMajor = GARNET_NATIVE_ABI_VERSION;
    hs.probeAbiMinor = 0u; /* ABI v2.0 resets minor to 0! */

    struct garnet_va_gva_backend backend = {
        .userCtx = &hs,
        .probe = hybrid_probe,
        .open_device = hybrid_open,
        .close_device = hybrid_close,
        .create_context = hybrid_create_ctx,
        .destroy_context = hybrid_destroy_ctx,
        .submit_command = hybrid_submit,
        .query_fence = hybrid_query,
    };
    garnet_va_gva_set_backend(&backend);

    const uint32_t svcs[1] = { 1u };
    struct garnet_avd_create_input cin;
    memset(&cin, 0, sizeof(cin));
    cin.selectedIndex = 0; cin.services = svcs; cin.serviceMask = 1u;
    struct garnet_avd_driver_capability cap;
    memset(&cap, 0, sizeof(cap));

    /* (A) ABI 1.14 fails closed, while ABI v2.0 (major=2, minor=0) succeeds. */
    hs.probeAbiMajor = 1u; hs.probeAbiMinor = 14u;
    struct garnet_avd_accelerator *accel = NULL;
    assert(AVD_CreateAVDAccelerator(&accel, &cin, &cap) != GARNET_AVD_OK);
    assert(accel == NULL);

    hs.probeAbiMajor = 2u; hs.probeAbiMinor = 0u;
    unsetenv("GARNET_VCN_NATIVE");
    assert(AVD_CreateAVDAccelerator(&accel, &cin, &cap) == GARNET_AVD_OK);
    struct garnet_avd_data_path *dp = NULL;
    struct garnet_avd_data_path_create_input dpIn = { .flags = 0u, .accelerator = accel };
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);

    /* (B) Default ON: 16 concurrent H.264 decode commands via Native VCN 5.0 + OOO retirement. */
    struct garnet_avd_context_config h264Cfg = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .width = 640u, .height = 360u,
        .srcFourCC = GARNET_AVD_FOURCC_RAWB, .dstFourCC = GARNET_AVD_FOURCC_NV12,
    };
    const struct garnet_avd_context_config *cfgs1[1] = { &h264Cfg };
    void *h1[1] = { NULL };
    struct garnet_avd_context_config_array arr1 = { .count = 1u, .items = cfgs1, .outHandles = h1 };
    struct garnet_avd_create_contexts_io cio1 = { .configs = &arr1 };
    assert(accel->createMediaContexts(dp, &cio1) == GARNET_AVD_OK);
    assert(hs.lastCtx->nativeActive);

    void *toks[16];
    for (uint32_t i = 0u; i < 16u; ++i) {
        struct garnet_avd_command cmd = {
            .domain = GARNET_AVD_DOMAIN_DECODE,
            .functionBit = GARNET_AVD_DEC_H264,
            .mediaContext = h1[0],
        };
        const struct garnet_avd_command *items[1] = { &cmd };
        struct garnet_avd_command_list cl = { .count = 1u, .items = items };
        struct garnet_avd_command_token_list tl = { .count = 1u, .tokens = &toks[i] };
        assert(accel->scheduleCommands(dp, &cl, &tl) == GARNET_AVD_OK);
    }
    assert(hs.nativeSubmits == 16u && hs.vkFallbackSubmits == 0u);
    assert(gm.validIbs >= 16u);
    /* Retire out of order (reverse). */
    for (int i = 15; i >= 0; --i) {
        assert(gva_query_one_token(accel, dp, toks[i]) == GARNET_AVD_CMD_STATUS_COMPLETE);
    }
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    gva_vcn5_mock_assert_clean(&gm);

    /* (C) GARNET_VCN_NATIVE=0 kill-switch -> zero native opens, routes directly to Vulkan fallback. */
    setenv("GARNET_VCN_NATIVE", "0", 1);
    const uint32_t opensBeforeKill = gm.openCalls;
    accel = NULL; dp = NULL;
    assert(AVD_CreateAVDAccelerator(&accel, &cin, &cap) == GARNET_AVD_OK);
    dpIn.accelerator = accel;
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);
    assert(accel->createMediaContexts(dp, &cio1) == GARNET_AVD_OK);
    assert(!hs.lastCtx->nativeActive);
    assert(hs.lastFallbackReason == GARNET_VCN5_FALLBACK_ENV_DISABLED);
    assert(gm.openCalls == opensBeforeKill);
    {
        struct garnet_avd_command cmd = { .domain = GARNET_AVD_DOMAIN_DECODE, .functionBit = GARNET_AVD_DEC_H264, .mediaContext = h1[0] };
        const struct garnet_avd_command *items[1] = { &cmd };
        void *tok = NULL;
        struct garnet_avd_command_list cl = { .count = 1u, .items = items };
        struct garnet_avd_command_token_list tl = { .count = 1u, .tokens = &tok };
        assert(accel->scheduleCommands(dp, &cl, &tl) == GARNET_AVD_OK);
        assert(gva_query_one_token(accel, dp, tok) == GARNET_AVD_CMD_STATUS_COMPLETE);
    }
    assert(hs.vkFallbackSubmits == 1u);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    unsetenv("GARNET_VCN_NATIVE");
    gva_vcn5_mock_assert_clean(&gm);

    /* (D) Missing RDNA4N_CAP_VCN5_MULTI_SUBMIT -> seamless fallback, 0 leaks. */
    gm.infoFlags &= ~RDNA4N_CAP_VCN5_MULTI_SUBMIT;
    accel = NULL; dp = NULL;
    assert(AVD_CreateAVDAccelerator(&accel, &cin, &cap) == GARNET_AVD_OK);
    dpIn.accelerator = accel;
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);
    assert(accel->createMediaContexts(dp, &cio1) == GARNET_AVD_OK);
    assert(!hs.lastCtx->nativeActive);
    assert(hs.lastFallbackReason == GARNET_VCN5_FALLBACK_NO_CAP_MULTI_SUBMIT);
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    gm.infoFlags |= RDNA4N_CAP_VCN5_MULTI_SUBMIT;
    gva_vcn5_mock_assert_clean(&gm);

    /* (E) Mid-stream HEVC encode submit error + timeout -> automatic teardown & seamless Vulkan fallback, 0 leaks. */
    accel = NULL; dp = NULL;
    assert(AVD_CreateAVDAccelerator(&accel, &cin, &cap) == GARNET_AVD_OK);
    dpIn.accelerator = accel;
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);
    struct garnet_avd_context_config hevcEncCfg = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_HEVC,
        .width = 640u, .height = 360u,
        .srcFourCC = GARNET_AVD_FOURCC_NV12, .dstFourCC = GARNET_AVD_FOURCC_RAWB,
    };
    const struct garnet_avd_context_config *cfgsEnc[1] = { &hevcEncCfg };
    void *hEnc[1] = { NULL };
    struct garnet_avd_context_config_array arrEnc = { .count = 1u, .items = cfgsEnc, .outHandles = hEnc };
    struct garnet_avd_create_contexts_io cioEnc = { .configs = &arrEnc };
    assert(accel->createMediaContexts(dp, &cioEnc) == GARNET_AVD_OK);
    assert(hs.lastCtx->nativeActive);

    /* Force submit failure on the next native IB -> must tear down native and succeed via Vulkan fallback! */
    gm.failSubmitAt = gm.submitCalls + 1u;
    const uint32_t vkBefore = hs.vkFallbackSubmits;
    {
        struct garnet_avd_command cmd = { .domain = GARNET_AVD_DOMAIN_ENCODE, .functionBit = GARNET_AVD_ENC_HEVC, .mediaContext = hEnc[0] };
        const struct garnet_avd_command *items[1] = { &cmd };
        void *tok = NULL;
        struct garnet_avd_command_list cl = { .count = 1u, .items = items };
        struct garnet_avd_command_token_list tl = { .count = 1u, .tokens = &tok };
        assert(accel->scheduleCommands(dp, &cl, &tl) == GARNET_AVD_OK);
        assert(!hs.lastCtx->nativeActive);
        assert(hs.lastFallbackReason == GARNET_VCN5_FALLBACK_SUBMIT_ERROR);
        assert(hs.vkFallbackSubmits == vkBefore + 1u);
        assert(gva_query_one_token(accel, dp, tok) == GARNET_AVD_CMD_STATUS_COMPLETE);
    }
    gm.failSubmitAt = 0u;
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    gva_vcn5_mock_assert_clean(&gm);

    /* (F) Mid-stream native wait timeout -> quarantines wedged DMA BOs, closes conn/ctx, latches fallback. */
    accel = NULL; dp = NULL;
    assert(AVD_CreateAVDAccelerator(&accel, &cin, &cap) == GARNET_AVD_OK);
    dpIn.accelerator = accel;
    assert(accel->createDataPath(&dp, &dpIn) == GARNET_AVD_OK);
    assert(accel->createMediaContexts(dp, &cio1) == GARNET_AVD_OK);
    assert(hs.lastCtx->nativeActive);
    {
        struct garnet_avd_command cmd = { .domain = GARNET_AVD_DOMAIN_DECODE, .functionBit = GARNET_AVD_DEC_H264, .mediaContext = h1[0] };
        const struct garnet_avd_command *items[1] = { &cmd };
        void *tok = NULL;
        struct garnet_avd_command_list cl = { .count = 1u, .items = items };
        struct garnet_avd_command_token_list tl = { .count = 1u, .tokens = &tok };
        assert(accel->scheduleCommands(dp, &cl, &tl) == GARNET_AVD_OK);
        gm.timeoutWaitAt = gm.waitCalls + 1u;
        assert(gva_query_one_token(accel, dp, tok) == GARNET_AVD_CMD_STATUS_FAILED);
        assert(!hs.lastCtx->nativeActive);
        assert(hs.lastFallbackReason == GARNET_VCN5_FALLBACK_TIMEOUT);
        assert(gm.liveHandles == 0u && gm.liveCtxs == 0u && gm.liveBos > 0u);
        gm.timeoutWaitAt = 0u;
        /* Next frame seamlessly executes on latched Vulkan fallback. */
        const uint32_t vkBefore2 = hs.vkFallbackSubmits;
        assert(accel->scheduleCommands(dp, &cl, &tl) == GARNET_AVD_OK);
        assert(hs.vkFallbackSubmits == vkBefore2 + 1u);
        assert(gva_query_one_token(accel, dp, tok) == GARNET_AVD_CMD_STATUS_COMPLETE);
    }
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);

    garnet_va_gva_set_backend(NULL);
    garnet_vcn5_set_transport(NULL);
    gva_vcn5_mock_destroy(&gm);
}

static void test_avc_parsed_parameters(void) {
    const uint32_t sequence[0x850 / 4] = {
        [4 / 4] = 100, [0x24 / 4] = 41, [0x28 / 4] = 2, [0x2c / 4] = 1,
        [0x820 / 4] = 3, [0x828 / 4] = 119, [0x82c / 4] = 67,
        [0x830 / 4] = 1, [0x83c / 4] = 1, [0x84c / 4] = 4,
    };
    const uint32_t picture[0x484 / 4] = { [4 / 4] = 7, [8 / 4] = 2, [0xc / 4] = 1 };
    const void *command[GARNET_AVD_H264_DEC_PPS_OFF / sizeof(void *) + 1] = {
        [GARNET_AVD_H264_DEC_PIC_PARAMS_OFF / sizeof(void *)] = sequence,
        [GARNET_AVD_H264_DEC_PPS_OFF / sizeof(void *)] = picture,
    };
    struct garnet_avd_headers headers;
    assert(garnet_avd_avc_headers(command, 1920, 1080, &headers));
    struct garnet_vt_h264_parameters decoded;
    assert(garnet_vt_h264_parameters_init(&decoded, headers.bytes + 4, headers.length[0] - 4,
        headers.bytes + headers.length[0] + 4, headers.length[1] - 4) == VK_SUCCESS);
    assert(decoded.sps.profile_idc == STD_VIDEO_H264_PROFILE_IDC_HIGH && decoded.sps.max_num_ref_frames == 3);
    assert(decoded.sps.pic_width_in_mbs_minus1 == 119 && decoded.sps.frame_crop_bottom_offset == 4);
    assert(decoded.pps.pic_parameter_set_id == 7 && decoded.pps.seq_parameter_set_id == 2);
    assert(decoded.pps.flags.entropy_coding_mode_flag);
}

static void test_hevc_parsed_parameters(void) {
    uint32_t sequence[(0x8e82 + 3) / 4] = {
        [0] = 3, [8 / 4] = 1, [0x14 / 4] = 2, [0x40 / 4] = 153,
        [0xe04 / 4] = 1, [0xe08 / 4] = 1, [0xe10 / 4] = 3840, [0xe14 / 4] = 2160,
        [0xe2c / 4] = 2, [0xe30 / 4] = 2, [0xe3c / 4] = 4,
        [0x2a4c / 4] = 1, /* One set with reference pictures at POC -2 and +4. */
        [0x2b2c / 4] = 1, [0x2b30 / 4] = 1, [0x2b34 / 4] = 2,
        [0x2b38 / 4] = 1, [0x2b58 / 4] = (uint32_t)-2, [0x2b98 / 4] = 4,
    };
    const uint32_t picture[(0x19e5 + 3) / 4] = { [0] = 6, [1] = 1 };
    const void *command[GARNET_AVD_HEVC_DEC_PPS_OFF / sizeof(void *) + 1] = {
        [GARNET_AVD_HEVC_DEC_PIC_PARAMS_OFF / sizeof(void *)] = sequence,
        [GARNET_AVD_HEVC_DEC_PPS_OFF / sizeof(void *)] = picture,
    };
    struct garnet_avd_headers headers;
    assert(garnet_avd_hevc_headers(command, 3840, 2160, 10, &headers));
    const uint8_t *nals[3];
    size_t sizes[3], offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        nals[i] = headers.bytes + offset + 4;
        sizes[i] = headers.length[i] - 4;
        offset += headers.length[i];
    }
    struct garnet_vt_h265_parameters decoded;
    assert(garnet_vt_h265_parameters_init(&decoded, nals, sizes) == VK_SUCCESS);
    assert(decoded.sps.pic_width_in_luma_samples == 3840 && decoded.sps.bit_depth_luma_minus8 == 2);
    assert(decoded.sps.sps_video_parameter_set_id == 3 && decoded.pps.pps_pic_parameter_set_id == 6);
    assert(decoded.shortTermCount == 1 && decoded.shortTerm[0].used_by_curr_pic_s0_flag == 1);
    assert(decoded.shortTerm[0].delta_poc_s0_minus1[0] == 1 && decoded.shortTerm[0].delta_poc_s1_minus1[0] == 3);
    sequence[0x2b34 / 4] = 3;
    assert(!garnet_avd_hevc_headers(command, 3840, 2160, 10, &headers));
}

int main(void) {
    test_avc_parsed_parameters();
    test_hevc_parsed_parameters();
    test_abi_layouts();
    test_route_policy();
    test_fail_closed_guards();
    test_lazy_device_open_and_refcount();
    test_concurrent_heic_pool_isolation();
    test_explicit_per_context_buffer_pools();
    test_safe_read_bad_pointers();
    test_safe_write_bad_pointers();
    test_batch_rollback_release_fence_and_encode_formats();
    test_macos26_abi_and_live_roundtrip();
    test_mock_session_lifecycle();
    test_iosurface_handoff_and_caps();
    test_pool_exhaustion_handles_and_lifecycle();
    test_vcn5_native_primary_and_fallback();
    puts("PASS test-va-gva");
    return 0;
}
