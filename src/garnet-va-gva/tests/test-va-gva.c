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
    const void *lastBitstreamData;
    uint32_t lastBitstreamOffset;
    uint32_t lastBitstreamBytes;
    uint32_t lastPoolType;
    uint32_t lastPoolIndex;
    bool lastHasPoolRef;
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
    m->lastBitstreamData = desc->bitstreamData;
    m->lastBitstreamOffset = desc->bitstreamOffset;
    m->lastBitstreamBytes = desc->bitstreamBytes;
    m->lastPoolType = desc->poolType;
    m->lastPoolIndex = desc->poolIndex;
    m->lastHasPoolRef = desc->hasPoolRef;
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
    /* DRM sub-paths must fail closed. */
    clearChain.chainedNext = &decVp9;
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_REJECT);
    clearChain.chainedNext = NULL;
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_REJECT);
    clearChain.chainedNext = &decH264;
    clearChain.param1 = 1u;
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_REJECT);
    clearChain.param1 = 0u;
    clearChain.functionBit = 2ull;
    assert(garnet_avd_classify_context(&clearChain, true) == GARNET_AVD_ROUTE_REJECT);
    clearChain.functionBit = GARNET_AVD_CHAIN_CLEAR;
    decH264.param1 = 1u;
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
           cap.capsTable->functions[3]->chainedNext == cap.capsTable->functions[0] &&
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

    /* Buffer pool info: exact 6 dwords {0x40, 0x80, 0, 0, 0, 0x80} across valid domains; subMode==1 fails. */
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
        assert(poolInfo.minBuffers == 0x40u && poolInfo.maxBuffers == 0x80u &&
               poolInfo.reserved2[0] == 0u && poolInfo.reserved2[1] == 0u &&
               poolInfo.maxBufferBytes == 0u && poolInfo.alignment == 0x80u);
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
    assert(m.createCtxCalls == 1 && m.destroyCtxCalls == 1);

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
    assert(capOut[0] == 64u && capOut[1] == 64u &&
           capOut[2] == GARNET_AVD_HEVC_DEC_MAX_WIDTH &&
           capOut[3] == GARNET_AVD_HEVC_DEC_MAX_HEIGHT &&
           capOut[4] == 10u && capOut[5] == GARNET_AVD_HEVC_MAX_LEVEL &&
           capOut[6] == GARNET_AVD_HEVC_PROFILE_MASK);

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

    /* ScheduleCommands: pool indexing from codecParams, OOB rejection, and 0x80 refusal. */
    uint8_t h264Params[0x280];
    memset(h264Params, 0, sizeof(h264Params));
    uint32_t pType = GARNET_AVD_BUFPOOL_SECONDARY;
    uint32_t pIdx = 2u;
    memcpy(h264Params + GARNET_AVD_H264_DEC_POOL_TYPE_OFF, &pType, sizeof(pType));
    memcpy(h264Params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &pIdx, sizeof(pIdx));

    struct garnet_avd_command h264Cmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = ctxHandles[0],
        .codecParams = h264Params,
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
    pIdx = 3u; /* secondary pool has 3 buffers (0..2) */
    memcpy(h264Params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &pIdx, sizeof(pIdx));
    const struct garnet_avd_command *oneH264[1] = { &h264Cmd };
    void *oneTok[1] = {0};
    struct garnet_avd_command_list oneList = { .count = 1u, .items = oneH264 };
    struct garnet_avd_command_token_list oneTokList = { .count = 1u, .tokens = oneTok };
    assert(accel->scheduleCommands(dp, &oneList, &oneTokList) == GARNET_AVD_ERR_INVALID_ARG);
    pType = GARNET_AVD_BUFPOOL_AUX; /* not allocated */
    pIdx = 0u;
    memcpy(h264Params + GARNET_AVD_H264_DEC_POOL_TYPE_OFF, &pType, sizeof(pType));
    memcpy(h264Params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &pIdx, sizeof(pIdx));
    assert(accel->scheduleCommands(dp, &oneList, &oneTokList) == GARNET_AVD_ERR_INVALID_ARG);
    assert(m.submitCalls == 0);

    /* Valid H.264 decode selects SECONDARY[2] instead of hardcoded PRIMARY[0]. */
    pType = GARNET_AVD_BUFPOOL_SECONDARY;
    pIdx = 2u;
    memcpy(h264Params + GARNET_AVD_H264_DEC_POOL_TYPE_OFF, &pType, sizeof(pType));
    memcpy(h264Params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &pIdx, sizeof(pIdx));
    assert(accel->scheduleCommands(dp, &oneList, &oneTokList) == GARNET_AVD_OK);
    assert(m.submitCalls == 1 && m.lastRoute == GARNET_AVD_ROUTE_H264_DECODE &&
           m.lastHasPoolRef && m.lastPoolType == GARNET_AVD_BUFPOOL_SECONDARY &&
           m.lastPoolIndex == 2u && m.lastBitstreamData == secBufPtrs[2] &&
           m.lastBitstreamBytes == 8192u);
    struct garnet_avd_command_query oneQ = { .token = oneTok[0], .waitMode = 1u };
    struct garnet_avd_command_query_list oneQList = { .count = 1u, .items = &oneQ };
    assert(accel->queryCommandCompletion(dp, &oneQList) == GARNET_AVD_OK);

    /* Valid H.264 encode selects PRIMARY[1] from codecParams +0x00/+0x04. */
    uint32_t encParams[2] = { GARNET_AVD_BUFPOOL_PRIMARY, 1u };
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
           m.lastBitstreamBytes == 4096u);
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

    m.createCtxFailAt = 0;
    assert(accel->createMediaContexts(dp, &decOnlyIo) == GARNET_AVD_OK);
    assert(accel->allocateBufferPool(dp, &poolAlloc) == GARNET_AVD_OK);
    assert(accel->allocateSurfacePool(dp, &surfAlloc) == GARNET_AVD_OK);
    /* Destroy data path without explicitly deleting contexts or freeing buffer/surface pools: ASan/LSan verifies zero leaks. */
    assert(accel->destroyDataPath(dp) == GARNET_AVD_OK);
    assert(AVD_DestroyAVDAccelerator(accel) == GARNET_AVD_OK);
    assert(m.openCalls == 1 && m.closeCalls == 1);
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

    /* Calibrated encode function parameter caps query + invalid mediaContext rejection. */
    uint32_t encCaps[7] = {0};
    struct garnet_avd_function_param encFp = {
        .domain = GARNET_AVD_DOMAIN_ENCODE,
        .functionBit = GARNET_AVD_ENC_HEVC,
        .mediaContext = NULL,
        .paramTag = GARNET_AVD_FPARAM_CAPS,
        .paramData = encCaps,
    };
    struct garnet_avd_function_param_list encFpList = { .count = 1u, .items = &encFp };
    assert(accel->getFunctionParameter(dp, &encFpList) == GARNET_AVD_OK);
    assert(encCaps[0] == 384u && encCaps[2] == 4096u && encCaps[3] == 2304u && encCaps[4] == 10u);
    encFp.mediaContext = (uint8_t *)handles32[0] + 1u; /* misaligned */
    assert(accel->getFunctionParameter(dp, &encFpList) == GARNET_AVD_ERR_INVALID_ARG);
    encFp.mediaContext = handles32[0]; /* route mismatch (H264 decode vs HEVC encode) */
    assert(accel->getFunctionParameter(dp, &encFpList) == GARNET_AVD_ERR_INVALID_ARG);

    /* Bitstream slice window in codecParams + chainedOutputCmd & dependency cycle validation. */
    uint8_t h264Params[0x280];
    memset(h264Params, 0, sizeof(h264Params));
    uint32_t pType = GARNET_AVD_BUFPOOL_PRIMARY, pIdx = 2u, bsOff = 256u, bsLen = 1024u;
    memcpy(h264Params + GARNET_AVD_H264_DEC_POOL_TYPE_OFF, &pType, 4u);
    memcpy(h264Params + GARNET_AVD_H264_DEC_POOL_INDEX_OFF, &pIdx, 4u);
    memcpy(h264Params + GARNET_AVD_H264_DEC_BS_OFFSET_OFF, &bsOff, 4u);
    memcpy(h264Params + GARNET_AVD_H264_DEC_BS_BYTES_OFF, &bsLen, 4u);

    struct garnet_avd_command ppCmd = {
        .domain = GARNET_AVD_DOMAIN_POSTPROC,
        .functionBit = GARNET_AVD_PP_OUTPUT,
        .mediaContext = recHandles[1],
    };
    struct garnet_avd_command decCmd = {
        .domain = GARNET_AVD_DOMAIN_DECODE,
        .functionBit = GARNET_AVD_DEC_H264,
        .mediaContext = handles32[0],
        .codecParams = h264Params,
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
    bsOff = 8000u;
    bsLen = 512u; /* 8000 + 512 > 8192 */
    memcpy(h264Params + GARNET_AVD_H264_DEC_BS_OFFSET_OFF, &bsOff, 4u);
    memcpy(h264Params + GARNET_AVD_H264_DEC_BS_BYTES_OFF, &bsLen, 4u);
    assert(accel->scheduleCommands(dp, &cList, &tList) == GARNET_AVD_ERR_INVALID_ARG);
    assert(m.submitCalls == 0);

    /* Valid slice window propagates offset & exact pointer into pool buffer. */
    bsOff = 256u;
    bsLen = 1024u;
    memcpy(h264Params + GARNET_AVD_H264_DEC_BS_OFFSET_OFF, &bsOff, 4u);
    memcpy(h264Params + GARNET_AVD_H264_DEC_BS_BYTES_OFF, &bsLen, 4u);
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

int main(void) {
    test_abi_layouts();
    test_route_policy();
    test_fail_closed_guards();
    test_mock_session_lifecycle();
    test_iosurface_handoff_and_caps();
    test_pool_exhaustion_handles_and_lifecycle();
    puts("PASS test-va-gva");
    return 0;
}
