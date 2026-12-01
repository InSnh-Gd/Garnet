#include "garnet_va_gva_bridge.h"

#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdio.h>
#include <sys/sysctl.h>
#include <unistd.h>
#ifdef GARNET_VA_GVA_WITH_VT
#include "../garnet-vt/garnet_vt_device.h"
#endif
#endif

#define GARNET_AVD_MAX_ENGINES       2u
#define GARNET_AVD_MAX_CAP_ENTRIES   8u
#define GARNET_AVD_MAX_POOLS         3u
#define GARNET_AVD_MAX_SURF_POOLS    2u
#define GARNET_AVD_MAX_CONTEXTS      32u
#define GARNET_AVD_MAX_TOKENS        64u
#define GARNET_AVD_CAP_BANDWIDTH_BPS 1000000000ull
#define GARNET_AVD_GFX_BANDWIDTH_BPS 0x500000000ull

struct garnet_avd_pool_slot {
    bool active;
    uint32_t poolType;
    uint32_t bufferSize;
    uint32_t bufferCount;
    void *buffers[GARNET_AVD_POOL_MAX_BUFFERS];
};

struct garnet_avd_surf_pool_slot {
    bool active;
    uint32_t poolType;
    uint32_t width;
    uint32_t height;
    uint32_t surfaceCount;
    size_t bufferBytes;
    void *buffers[GARNET_AVD_POOL_MAX_BUFFERS];
};

struct garnet_avd_media_ctx {
    bool active;
    enum garnet_avd_route route;
    uint32_t width;
    uint32_t height;
    void *backendCtx;
};

struct garnet_avd_cmd_token {
    bool active;
    uint64_t fence;
    enum garnet_avd_route route;
};

struct garnet_avd_private {
    struct garnet_va_gva_backend backend;
    uint32_t service;
    uint32_t rendererId;
    bool allowEncode;
    void *backendDev;

    struct garnet_avd_engine_info engines[GARNET_AVD_MAX_ENGINES];
    const struct garnet_avd_engine_info *enginePtrs[GARNET_AVD_MAX_ENGINES];
    struct garnet_avd_media_function_cap funcCaps[GARNET_AVD_MAX_CAP_ENTRIES];
    const struct garnet_avd_media_function_cap *funcPtrs[GARNET_AVD_MAX_CAP_ENTRIES];
    struct garnet_avd_device_caps_table capsTable;
};

struct garnet_avd_data_path {
    struct garnet_avd_private *owner;
    struct garnet_avd_pool_slot bufPools[GARNET_AVD_MAX_POOLS];
    struct garnet_avd_surf_pool_slot surfPools[GARNET_AVD_MAX_SURF_POOLS];
    struct garnet_avd_media_ctx contexts[GARNET_AVD_MAX_CONTEXTS];
    struct garnet_avd_cmd_token tokens[GARNET_AVD_MAX_TOKENS];
    uint32_t nextTokenSlot;
};

static struct garnet_va_gva_backend g_override_backend;
static bool g_has_override_backend = false;

void garnet_va_gva_set_backend(const struct garnet_va_gva_backend *backend) {
    if (backend) {
        g_override_backend = *backend;
        g_has_override_backend = true;
    } else {
        memset(&g_override_backend, 0, sizeof(g_override_backend));
        g_has_override_backend = false;
    }
}

/* Default non-macOS backend fails closed unless tests attach a mock. */
#ifndef __APPLE__
static bool garnet_default_probe(void *userCtx,
                                 uint32_t service,
                                 struct garnet_gva_probe_state *outState,
                                 uint32_t *outRendererId,
                                 bool *outAllowEncode) {
    (void)userCtx;
    (void)service;
    if (outState) memset(outState, 0, sizeof(*outState));
    if (outRendererId) *outRendererId = 0u;
    if (outAllowEncode) *outAllowEncode = false;
    return false;
}

static struct garnet_va_gva_backend garnet_active_backend(void) {
    if (g_has_override_backend) return g_override_backend;
    struct garnet_va_gva_backend b;
    memset(&b, 0, sizeof(b));
    b.probe = garnet_default_probe;
    return b;
}
#else
static bool garnet_apple_read_u32_prop(io_service_t svc, CFStringRef key, uint32_t *out) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!prop) return false;
    bool ok = false;
    if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
        int32_t v = 0;
        if (CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt32Type, &v)) {
            *out = (uint32_t)v;
            ok = true;
        }
    } else if (CFGetTypeID(prop) == CFDataGetTypeID() &&
               CFDataGetLength((CFDataRef)prop) >= (CFIndex)sizeof(uint32_t)) {
        uint32_t v = 0;
        CFDataGetBytes((CFDataRef)prop, CFRangeMake(0, (CFIndex)sizeof(uint32_t)), (UInt8 *)&v);
        *out = v;
        ok = true;
    }
    CFRelease(prop);
    return ok;
}

static bool garnet_apple_probe_kernel(io_service_t svc, struct garnet_gva_probe_state *st) {
    if (geteuid() < RDNA4G_APP_MIN_EUID) return false;

    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = KERN_FAILURE;
    for (int tries = 0;; ++tries) {
        kr = IOServiceOpen(svc, mach_task_self(), RDNA4G_UC_TYPE, &conn);
        if (!rdna4g_probe_retry((uint32_t)kr, tries)) break;
        usleep(10000);
    }
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
        return false;
    }

    uint64_t helloIn[2] = { 1ull, RDNA4G_HELLO_F_MINOR };
    uint64_t helloOut[4] = { 0, 0, 0, 0 };
    uint32_t helloOutCnt = 4u;
    kr = IOConnectCallScalarMethod(conn, RDNA4G_SEL_HELLO,
                                   helloIn, 2u, helloOut, &helloOutCnt);
    if (kr != KERN_SUCCESS) {
        IOServiceClose(conn);
        return false;
    }

    uint8_t info[RDNA4G_INFO_SIZE];
    memset(info, 0, sizeof(info));
    size_t infoLen = sizeof(info);
    kr = IOConnectCallStructMethod(conn, RDNA4G_SEL_QUERYINFO, NULL, 0, info, &infoLen);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS || infoLen < RDNA4G_INFO_SIZE) return false;

    memcpy(&st->infoFlags, info + RDNA4G_INFO_FLAGS_OFF, sizeof(st->infoFlags));
    memcpy(&st->abiMinor, info + RDNA4G_INFO_MINOR_OFF, sizeof(st->abiMinor));
    memcpy(&st->budgetFlags, info + RDNA4G_INFO_BUDGET_OFF, sizeof(st->budgetFlags));
    return true;
}

static bool garnet_apple_probe(void *userCtx,
                               uint32_t service,
                               struct garnet_gva_probe_state *outState,
                               uint32_t *outRendererId,
                               bool *outAllowEncode) {
    (void)userCtx;
    if (!outState || !outRendererId || !outAllowEncode || service == IO_OBJECT_NULL) return false;
    memset(outState, 0, sizeof(*outState));
    *outRendererId = 0u;
    *outAllowEncode = false;

    char verBuf[64];
    size_t verLen = sizeof(verBuf) - 1u;
    memset(verBuf, 0, sizeof(verBuf));
    if (sysctlbyname("kern.osproductversion", verBuf, &verLen, NULL, 0) != 0) return false;
    verBuf[sizeof(verBuf) - 1u] = '\0';
    outState->os = garnet_gva_parse_os_version(verBuf);

    const char *noVt = getenv("GARNET_NO_VT");
    outState->vtDisabled = (noVt && strcmp(noVt, "1") == 0);

    /* Opt-in requires IODVDBundleName == "GarnetVADriver" published by Garnet.kext under garnet-gva=1. */
    CFTypeRef bundleName = IORegistryEntryCreateCFProperty((io_service_t)service,
                                                           CFSTR("IODVDBundleName"),
                                                           kCFAllocatorDefault, 0);
    if (!bundleName) return false;
    bool bundleMatch = (CFGetTypeID(bundleName) == CFStringGetTypeID() &&
                        CFStringCompare((CFStringRef)bundleName, CFSTR("GarnetVADriver"), 0) == kCFCompareEqualTo);
    CFRelease(bundleName);
    if (!bundleMatch) return false;

    uint32_t rendererId = 0u;
    if (!garnet_apple_read_u32_prop((io_service_t)service, CFSTR("IOVARendererID"), &rendererId)) {
        return false;
    }

    if (!garnet_apple_probe_kernel((io_service_t)service, outState)) return false;

    outState->gvaOptIn = true;
    outState->bundleVerified = true;
    outState->resolvedSymbols = GARNET_GVA_SYM_REQUIRED_DECODE;
    outState->expectedStructBytes = GARNET_AVD_ACCELERATOR_BYTES;
    outState->observedStructBytes = sizeof(struct garnet_avd_accelerator);
    *outRendererId = rendererId;

    CFTypeRef encProp = IORegistryEntryCreateCFProperty((io_service_t)service,
                                                        CFSTR("IOGVAHEVCEncode"),
                                                        kCFAllocatorDefault, 0);
    if (encProp) {
        if (CFGetTypeID(encProp) == CFStringGetTypeID()) {
            *outAllowEncode =
                CFStringCompare((CFStringRef)encProp, CFSTR("1"), 0) == kCFCompareEqualTo;
        } else if (CFGetTypeID(encProp) == CFBooleanGetTypeID()) {
            *outAllowEncode = CFBooleanGetValue((CFBooleanRef)encProp);
        } else if (CFGetTypeID(encProp) == CFNumberGetTypeID()) {
            int32_t v = 0;
            *outAllowEncode = CFNumberGetValue((CFNumberRef)encProp, kCFNumberSInt32Type, &v) && v != 0;
        }
        CFRelease(encProp);
    }
    return true;
}

static int32_t garnet_apple_open_device(void *userCtx, uint32_t service, void **outDev) {
    (void)userCtx;
    (void)service;
#ifdef GARNET_VA_GVA_WITH_VT
    struct garnet_vt_device *dev = (struct garnet_vt_device *)calloc(1, sizeof(*dev));
    if (!dev) return GARNET_AVD_ERR_ALLOC;
    if (garnet_vt_acquire_device(dev, NULL, NULL, VK_QUEUE_VIDEO_DECODE_BIT_KHR, true) != VK_SUCCESS) {
        free(dev);
        return GARNET_AVD_ERR_CONTEXT_FAIL;
    }
    *outDev = dev;
    return GARNET_AVD_OK;
#else
    *outDev = NULL;
    return GARNET_AVD_ERR_UNSUPPORTED;
#endif
}

static void garnet_apple_close_device(void *userCtx, void *dev) {
    (void)userCtx;
#ifdef GARNET_VA_GVA_WITH_VT
    if (dev) {
        garnet_vt_close_device((struct garnet_vt_device *)dev);
        free(dev);
    }
#else
    (void)dev;
#endif
}

static int32_t garnet_apple_create_context(void *userCtx,
                                           void *dev,
                                           const struct garnet_va_gva_context_desc *desc,
                                           void **outCtx) {
    (void)userCtx;
    (void)dev;
    if (!desc || !outCtx) return GARNET_AVD_ERR_INVALID_ARG;
    struct garnet_va_gva_context_desc *ctx =
        (struct garnet_va_gva_context_desc *)calloc(1, sizeof(*ctx));
    if (!ctx) return GARNET_AVD_ERR_ALLOC;
    *ctx = *desc;
    *outCtx = ctx;
    return GARNET_AVD_OK;
}

static void garnet_apple_destroy_context(void *userCtx, void *dev, void *ctx) {
    (void)userCtx;
    (void)dev;
    free(ctx);
}

/*
 * shortcut: macOS AppleGVA per-frame codecParams bitstream-length offsets are
 * not yet live-verified on macOS 26.7.2 hardware; fail closed rather than
 * dispatching unverified offsets into VCN. Opt-in GARNET_GVA_PROBE_LOG=1 emits
 * read-only diagnostics of observed command metadata before returning
 * GARNET_AVD_ERR_UNSUPPORTED.
 */
static int32_t garnet_apple_submit_command(void *userCtx,
                                           void *dev,
                                           const struct garnet_va_gva_submit_desc *desc,
                                           uint64_t *outFence) {
    (void)userCtx;
    (void)dev;
    const char *probeLog = getenv("GARNET_GVA_PROBE_LOG");
    if (probeLog && strcmp(probeLog, "1") == 0 && desc) {
        fprintf(stderr,
                "garnet-va-gva: probe submit route=%u hasPool=%u poolType=0x%x poolIdx=%u "
                "bitstreamBytes=%u codecParams=%p chainedOutput=%p\n",
                (unsigned)desc->route,
                desc->hasPoolRef ? 1u : 0u,
                desc->poolType,
                desc->poolIndex,
                desc->bitstreamBytes,
                desc->codecParams,
                desc->chainedOutput);
    }
    if (outFence) *outFence = 0ull;
    return GARNET_AVD_ERR_UNSUPPORTED;
}

static int32_t garnet_apple_query_fence(void *userCtx,
                                        void *dev,
                                        uint64_t fence,
                                        bool wait,
                                        uint32_t *outStatus) {
    (void)userCtx;
    (void)dev;
    (void)fence;
    (void)wait;
    if (outStatus) *outStatus = GARNET_AVD_CMD_STATUS_FAILED;
    return GARNET_AVD_ERR_UNSUPPORTED;
}

static struct garnet_va_gva_backend garnet_active_backend(void) {
    if (g_has_override_backend) return g_override_backend;
    struct garnet_va_gva_backend b;
    memset(&b, 0, sizeof(b));
    b.probe = garnet_apple_probe;
    b.open_device = garnet_apple_open_device;
    b.close_device = garnet_apple_close_device;
    b.create_context = garnet_apple_create_context;
    b.destroy_context = garnet_apple_destroy_context;
    b.submit_command = garnet_apple_submit_command;
    b.query_fence = garnet_apple_query_fence;
    return b;
}
#endif

static uint32_t align_up_u32(uint32_t value, uint32_t alignment) {
    const uint32_t rem = value & (alignment - 1u);
    return rem == 0u ? value : value + (alignment - rem);
}

static void set_cap_formats(struct garnet_avd_media_function_cap *cap,
                            const uint32_t *inputs,
                            uint32_t inputCount,
                            const uint32_t *outputs,
                            uint32_t outputCount) {
    cap->inputFormatCount = inputCount;
    for (uint32_t i = 0u; i < inputCount && i < GARNET_AVD_FORMAT_SLOTS; ++i) {
        cap->inputs[i].fourcc = inputs[i];
        cap->inputs[i].flags = 1u;
    }
    cap->outputFormatCount = outputCount;
    for (uint32_t i = 0u; i < outputCount && i < GARNET_AVD_FORMAT_SLOTS; ++i) {
        cap->outputs[i].fourcc = outputs[i];
        cap->outputs[i].flags = 1u;
    }
}

static void init_caps_table(struct garnet_avd_private *priv) {
    /* VCN0 engine + graphics engine matching AMDRadeonVADriver2 discovery table. */
    priv->engines[0].engineId = 4u;
    memcpy(priv->engines[0].name, "vcn0 engine", 12u);
    priv->engines[0].bandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    priv->enginePtrs[0] = &priv->engines[0];

    priv->engines[1].engineId = 1u;
    memcpy(priv->engines[1].name, "graphics engine", 16u);
    priv->engines[1].bandwidth = GARNET_AVD_GFX_BANDWIDTH_BPS;
    priv->enginePtrs[1] = &priv->engines[1];

    const uint32_t fmtRawb[1] = { GARNET_AVD_FOURCC_RAWB };
    const uint32_t fmtNv12[1] = { GARNET_AVD_FOURCC_NV12 };
    const uint32_t fmtHevcOut[4] = {
        GARNET_AVD_FOURCC_NV12,
        GARNET_AVD_FOURCC_X420,
        GARNET_AVD_FOURCC_420F,
        GARNET_AVD_FOURCC_XF20,
    };

    uint32_t n = 0u;

    /* VCN post-processing output stage chained from decode entries. */
    struct garnet_avd_media_function_cap *pp = &priv->funcCaps[n];
    pp->domain = GARNET_AVD_DOMAIN_POSTPROC;
    pp->functionBit = GARNET_AVD_PP_OUTPUT;
    pp->engineId = 4u;
    pp->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    pp->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    set_cap_formats(pp, fmtNv12, 1u, fmtNv12, 1u);
    pp->chainedNext = NULL;
    priv->funcPtrs[n++] = pp;

    /* Graphics engine post-proc entry (domain=0x02, subtype=0x10, engineId=1). */
    struct garnet_avd_media_function_cap *gfxPp = &priv->funcCaps[n];
    gfxPp->domain = GARNET_AVD_DOMAIN_GFX_POSTPROC;
    gfxPp->functionBit = GARNET_AVD_GFX_PP_CONVERT;
    gfxPp->engineId = 1u;
    gfxPp->maxBandwidth = GARNET_AVD_GFX_BANDWIDTH_BPS;
    gfxPp->availBandwidth = GARNET_AVD_GFX_BANDWIDTH_BPS;
    set_cap_formats(gfxPp, fmtNv12, 1u, fmtNv12, 1u);
    gfxPp->chainedNext = NULL;
    priv->funcPtrs[n++] = gfxPp;

    /* H.264 decode */
    struct garnet_avd_media_function_cap *h264Dec = &priv->funcCaps[n];
    h264Dec->domain = GARNET_AVD_DOMAIN_DECODE;
    h264Dec->functionBit = GARNET_AVD_DEC_H264;
    h264Dec->engineId = 4u;
    h264Dec->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    h264Dec->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    set_cap_formats(h264Dec, fmtRawb, 1u, fmtNv12, 1u);
    h264Dec->chainedNext = pp;
    priv->funcPtrs[n++] = h264Dec;

    /* HEVC decode */
    struct garnet_avd_media_function_cap *hevcDec = &priv->funcCaps[n];
    hevcDec->domain = GARNET_AVD_DOMAIN_DECODE;
    hevcDec->functionBit = GARNET_AVD_DEC_HEVC;
    hevcDec->engineId = 4u;
    hevcDec->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    hevcDec->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    set_cap_formats(hevcDec, fmtRawb, 1u, fmtHevcOut, 4u);
    hevcDec->chainedNext = pp;
    priv->funcPtrs[n++] = hevcDec;

    /* AppleGVA discovery chain records (domain=0x80, subtype=1, rawb -> rawb). */
    struct garnet_avd_media_function_cap *h264Chain = &priv->funcCaps[n];
    h264Chain->domain = GARNET_AVD_DOMAIN_CHAIN;
    h264Chain->functionBit = GARNET_AVD_CHAIN_CLEAR;
    h264Chain->engineId = 4u;
    h264Chain->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    h264Chain->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    set_cap_formats(h264Chain, fmtRawb, 1u, fmtRawb, 1u);
    h264Chain->chainedNext = h264Dec;
    priv->funcPtrs[n++] = h264Chain;

    struct garnet_avd_media_function_cap *hevcChain = &priv->funcCaps[n];
    hevcChain->domain = GARNET_AVD_DOMAIN_CHAIN;
    hevcChain->functionBit = GARNET_AVD_CHAIN_CLEAR;
    hevcChain->engineId = 4u;
    hevcChain->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    hevcChain->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
    set_cap_formats(hevcChain, fmtRawb, 1u, fmtRawb, 1u);
    hevcChain->chainedNext = hevcDec;
    priv->funcPtrs[n++] = hevcChain;

    if (priv->allowEncode) {
        struct garnet_avd_media_function_cap *h264Enc = &priv->funcCaps[n];
        h264Enc->domain = GARNET_AVD_DOMAIN_ENCODE;
        h264Enc->functionBit = GARNET_AVD_ENC_H264;
        h264Enc->engineId = 4u;
        h264Enc->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
        h264Enc->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
        set_cap_formats(h264Enc, fmtNv12, 1u, fmtRawb, 1u);
        h264Enc->chainedNext = NULL;
        priv->funcPtrs[n++] = h264Enc;

        struct garnet_avd_media_function_cap *hevcEnc = &priv->funcCaps[n];
        hevcEnc->domain = GARNET_AVD_DOMAIN_ENCODE;
        hevcEnc->functionBit = GARNET_AVD_ENC_HEVC;
        hevcEnc->engineId = 4u;
        hevcEnc->maxBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
        hevcEnc->availBandwidth = GARNET_AVD_CAP_BANDWIDTH_BPS;
        set_cap_formats(hevcEnc, fmtNv12, 1u, fmtRawb, 1u);
        hevcEnc->chainedNext = NULL;
        priv->funcPtrs[n++] = hevcEnc;
    }

    priv->capsTable.engineCount = GARNET_AVD_MAX_ENGINES;
    priv->capsTable.engines = priv->enginePtrs;
    priv->capsTable.functionCount = n;
    priv->capsTable.functions = priv->funcPtrs;
}

static int pool_index_for_type(uint32_t poolType) {
    if (poolType == GARNET_AVD_BUFPOOL_PRIMARY) return 0;
    if (poolType == GARNET_AVD_BUFPOOL_SECONDARY) return 1;
    if (poolType == GARNET_AVD_BUFPOOL_AUX) return 2;
    return -1;
}

static int surf_pool_index_for_type(uint32_t poolType) {
    if (poolType == GARNET_AVD_SURFPOOL_MAIN) return 0;
    if (poolType == GARNET_AVD_SURFPOOL_ALT) return 1;
    return -1;
}

static void release_buffer_pool_slot(struct garnet_avd_pool_slot *slot) {
    for (uint32_t i = 0u; i < slot->bufferCount && i < GARNET_AVD_POOL_MAX_BUFFERS; ++i) {
        free(slot->buffers[i]);
        slot->buffers[i] = NULL;
    }
    slot->active = false;
    slot->bufferSize = 0u;
    slot->bufferCount = 0u;
}

static void release_surf_pool_slot(struct garnet_avd_surf_pool_slot *slot) {
    for (uint32_t i = 0u; i < slot->surfaceCount && i < GARNET_AVD_POOL_MAX_BUFFERS; ++i) {
        free(slot->buffers[i]);
        slot->buffers[i] = NULL;
    }
    slot->active = false;
    slot->width = 0u;
    slot->height = 0u;
    slot->surfaceCount = 0u;
    slot->bufferBytes = 0u;
}

static bool codec_params_pool_ref(enum garnet_avd_route route,
                                  const void *codecParams,
                                  uint32_t *outPoolType,
                                  uint32_t *outPoolIndex) {
    if (!codecParams || !outPoolType || !outPoolIndex) return false;
    const uint8_t *base = (const uint8_t *)codecParams;
    uint32_t typeOff = 0u, idxOff = 0u;
    if (route == GARNET_AVD_ROUTE_H264_DECODE) {
        typeOff = GARNET_AVD_H264_DEC_POOL_TYPE_OFF;
        idxOff = GARNET_AVD_H264_DEC_POOL_INDEX_OFF;
    } else if (route == GARNET_AVD_ROUTE_H264_ENCODE || route == GARNET_AVD_ROUTE_HEVC_ENCODE) {
        typeOff = GARNET_AVD_ENC_POOL_TYPE_OFF;
        idxOff = GARNET_AVD_ENC_POOL_INDEX_OFF;
    } else {
        return false;
    }
    memcpy(outPoolType, base + typeOff, sizeof(*outPoolType));
    memcpy(outPoolIndex, base + idxOff, sizeof(*outPoolIndex));
    return true;
}

static int32_t avd_create_data_path(struct garnet_avd_data_path **outDp,
                                    const struct garnet_avd_data_path_create_input *in) {
    if (!outDp || !in || !in->accelerator || !in->accelerator->driverPrivate) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    *outDp = NULL;
    struct garnet_avd_data_path *dp = (struct garnet_avd_data_path *)calloc(1, sizeof(*dp));
    if (!dp) return GARNET_AVD_ERR_ALLOC;
    dp->owner = (struct garnet_avd_private *)in->accelerator->driverPrivate;
    *outDp = dp;
    return GARNET_AVD_OK;
}

static int32_t avd_destroy_data_path(struct garnet_avd_data_path *dp) {
    if (!dp) return GARNET_AVD_ERR_INVALID_ARG;
    struct garnet_avd_private *priv = dp->owner;
    for (uint32_t i = 0u; i < GARNET_AVD_MAX_CONTEXTS; ++i) {
        if (dp->contexts[i].active) {
            if (priv && priv->backend.destroy_context) {
                priv->backend.destroy_context(priv->backend.userCtx,
                                              priv->backendDev,
                                              dp->contexts[i].backendCtx);
            }
            dp->contexts[i].active = false;
            dp->contexts[i].backendCtx = NULL;
        }
    }
    for (uint32_t i = 0u; i < GARNET_AVD_MAX_POOLS; ++i) {
        release_buffer_pool_slot(&dp->bufPools[i]);
    }
    for (uint32_t i = 0u; i < GARNET_AVD_MAX_SURF_POOLS; ++i) {
        release_surf_pool_slot(&dp->surfPools[i]);
    }
    free(dp);
    return GARNET_AVD_OK;
}

static int32_t avd_create_media_contexts(struct garnet_avd_data_path *dp,
                                         struct garnet_avd_create_contexts_io *io) {
    if (!dp || !io || !io->configs || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    struct garnet_avd_context_config_array *arr = io->configs;
    if (arr->count > 0u && (!arr->items || !arr->outHandles)) return GARNET_AVD_ERR_INVALID_ARG;
    if (arr->count > GARNET_AVD_MAX_CONTEXTS) return GARNET_AVD_ERR_INVALID_ARG;

    for (uint32_t i = 0u; i < arr->count; ++i) {
        arr->outHandles[i] = NULL;
    }

    struct garnet_avd_private *priv = dp->owner;
    for (uint32_t i = 0u; i < arr->count; ++i) {
        const struct garnet_avd_context_config *cfg = arr->items[i];
        if (!cfg) goto fail;
        const enum garnet_avd_route route =
            garnet_avd_classify_context(cfg, priv->allowEncode);
        if (route == GARNET_AVD_ROUTE_REJECT) goto fail;

        struct garnet_avd_media_ctx *slot = NULL;
        for (uint32_t k = 0u; k < GARNET_AVD_MAX_CONTEXTS; ++k) {
            if (!dp->contexts[k].active) {
                slot = &dp->contexts[k];
                break;
            }
        }
        if (!slot) goto fail;

        void *backendCtx = NULL;
        if (priv->backend.create_context) {
            struct garnet_va_gva_context_desc desc = {
                .route = route,
                .width = cfg->width,
                .height = cfg->height,
                .bitDepth = (cfg->param0 == 10u) ? 10u : 8u,
                .srcFourCC = cfg->srcFourCC,
                .dstFourCC = cfg->dstFourCC,
            };
            if (priv->backend.create_context(priv->backend.userCtx,
                                             priv->backendDev,
                                             &desc,
                                             &backendCtx) != GARNET_AVD_OK ||
                !backendCtx) {
                goto fail;
            }
        }

        slot->active = true;
        slot->route = route;
        slot->width = cfg->width;
        slot->height = cfg->height;
        slot->backendCtx = backendCtx;
        arr->outHandles[i] = slot;
    }

    io->outCapsTable = &priv->capsTable;
    return GARNET_AVD_OK;

fail:
    for (uint32_t i = 0u; i < arr->count; ++i) {
        struct garnet_avd_media_ctx *ctx = (struct garnet_avd_media_ctx *)arr->outHandles[i];
        if (ctx && ctx->active) {
            if (priv->backend.destroy_context) {
                priv->backend.destroy_context(priv->backend.userCtx,
                                              priv->backendDev,
                                              ctx->backendCtx);
            }
            ctx->active = false;
            ctx->backendCtx = NULL;
        }
        arr->outHandles[i] = NULL;
    }
    io->outCapsTable = NULL;
    return GARNET_AVD_ERR_CONTEXT_FAIL;
}

static int32_t avd_delete_media_contexts(struct garnet_avd_data_path *dp,
                                         const struct garnet_avd_delete_contexts_in *in) {
    if (!dp || !in || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (in->count > 0u && !in->handles) return GARNET_AVD_ERR_INVALID_ARG;

    struct garnet_avd_private *priv = dp->owner;
    for (uint32_t i = 0u; i < in->count; ++i) {
        struct garnet_avd_media_ctx *ctx = (struct garnet_avd_media_ctx *)in->handles[i];
        if (!ctx) continue;
        if (ctx < &dp->contexts[0] || ctx >= &dp->contexts[GARNET_AVD_MAX_CONTEXTS]) {
            return GARNET_AVD_ERR_INVALID_ARG;
        }
        if (ctx->active) {
            if (priv->backend.destroy_context) {
                priv->backend.destroy_context(priv->backend.userCtx,
                                              priv->backendDev,
                                              ctx->backendCtx);
            }
            ctx->active = false;
            ctx->backendCtx = NULL;
        }
    }
    return GARNET_AVD_OK;
}

static int32_t avd_get_buffer_pool_info(struct garnet_avd_data_path *dp,
                                        struct garnet_avd_buffer_pool_info *io) {
    if (!dp || !io) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->domain != GARNET_AVD_DOMAIN_DECODE &&
        io->domain != GARNET_AVD_DOMAIN_GFX_POSTPROC &&
        io->domain != GARNET_AVD_DOMAIN_POSTPROC &&
        io->domain != GARNET_AVD_DOMAIN_ENCODE &&
        io->domain != GARNET_AVD_DOMAIN_CHAIN) {
        return GARNET_AVD_ERR_UNSUPPORTED;
    }
    if (io->subMode == 1u) return GARNET_AVD_ERR_UNSUPPORTED;
    /* 6 output dwords at +0x1c..+0x33 matching AMDRadeonVADriver2 slot 5. */
    io->minBuffers = GARNET_AVD_POOL_INFO_DWORD0;
    io->maxBuffers = GARNET_AVD_POOL_INFO_DWORD1;
    io->reserved2[0] = 0u;
    io->reserved2[1] = 0u;
    io->maxBufferBytes = 0u;
    io->alignment = GARNET_AVD_POOL_INFO_DWORD5;
    return GARNET_AVD_OK;
}

static int32_t avd_allocate_buffer_pool(struct garnet_avd_data_path *dp,
                                        struct garnet_avd_buffer_pool_alloc *io) {
    if (!dp || !io || !io->outBufferPtrs) return GARNET_AVD_ERR_INVALID_ARG;
    const int idx = pool_index_for_type(io->poolType);
    if (idx < 0) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->bufferCount == 0u || io->bufferCount > GARNET_AVD_POOL_MAX_BUFFERS) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    if (io->bufferSize == 0u || io->bufferSize > GARNET_AVD_POOL_MAX_BYTES) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }

    struct garnet_avd_pool_slot *slot = &dp->bufPools[idx];
    if (slot->active) release_buffer_pool_slot(slot);

    slot->poolType = io->poolType;
    slot->bufferSize = io->bufferSize;
    slot->bufferCount = io->bufferCount;
    for (uint32_t i = 0u; i < io->bufferCount; ++i) {
        void *mem = calloc(1, io->bufferSize);
        if (!mem) {
            release_buffer_pool_slot(slot);
            for (uint32_t j = 0u; j < i; ++j) io->outBufferPtrs[j] = NULL;
            return GARNET_AVD_ERR_ALLOC;
        }
        slot->buffers[i] = mem;
        io->outBufferPtrs[i] = mem;
    }
    slot->active = true;
    return GARNET_AVD_OK;
}

static int32_t avd_free_buffer_pool(struct garnet_avd_data_path *dp, uint32_t poolType) {
    if (!dp) return GARNET_AVD_ERR_INVALID_ARG;
    const int idx = pool_index_for_type(poolType);
    if (idx < 0) return GARNET_AVD_ERR_INVALID_ARG;
    release_buffer_pool_slot(&dp->bufPools[idx]);
    return GARNET_AVD_OK;
}

static int32_t avd_get_surface_alignment(struct garnet_avd_data_path *dp,
                                         struct garnet_avd_surface_alignment *io) {
    if (!dp || !io || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (garnet_avd_classify_route(io->domain, io->functionBit, dp->owner->allowEncode) ==
        GARNET_AVD_ROUTE_REJECT) {
        return GARNET_AVD_ERR_UNSUPPORTED;
    }
    const bool is10Bit = (io->pixelFormat == GARNET_AVD_FOURCC_X420 ||
                          io->pixelFormat == GARNET_AVD_FOURCC_XF20);
    const bool is8Bit = (io->pixelFormat == GARNET_AVD_FOURCC_NV12 ||
                         io->pixelFormat == GARNET_AVD_FOURCC_420F);
    if (!is8Bit && !is10Bit) return GARNET_AVD_ERR_BAD_FORMAT;
    if (io->planeCount != 2u || io->width == 0u || io->height == 0u ||
        (is10Bit && io->width > (UINT32_MAX / 2u))) {
        return GARNET_AVD_ERR_BAD_FORMAT;
    }
    if (!io->outWidths || !io->outHeights || !io->outStrides || !io->outAligns) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }

    const uint32_t alignedH = align_up_u32(io->height, GARNET_AVD_SURFACE_HEIGHT_ALIGN);
    const uint32_t rowBytes = is10Bit ? (io->width * 2u) : io->width;
    const uint32_t alignedStride = align_up_u32(rowBytes, GARNET_AVD_SURFACE_ROW_ALIGN);
    io->outWidths[0] = io->width;
    io->outHeights[0] = alignedH;
    io->outStrides[0] = alignedStride;
    io->outAligns[0] = GARNET_AVD_SURFACE_ROW_ALIGN;

    io->outWidths[1] = io->width >> 1;
    io->outHeights[1] = alignedH >> 1;
    io->outStrides[1] = alignedStride;
    io->outAligns[1] = GARNET_AVD_SURFACE_ROW_ALIGN;
    return GARNET_AVD_OK;
}

static int32_t avd_allocate_surface_pool(struct garnet_avd_data_path *dp,
                                         struct garnet_avd_surface_pool_alloc *io) {
    if (!dp || !io || !io->entries) return GARNET_AVD_ERR_INVALID_ARG;
    const int idx = surf_pool_index_for_type(io->poolType);
    if (idx < 0) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->surfaceCount == 0u || io->surfaceCount > GARNET_AVD_POOL_MAX_BUFFERS) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    if (io->width == 0u || io->height == 0u) return GARNET_AVD_ERR_INVALID_ARG;
    const uint64_t bytes64 = (uint64_t)io->width * (uint64_t)io->height;
    if (bytes64 == 0ull || bytes64 > GARNET_AVD_POOL_MAX_BYTES) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }

    /* AppleGVA passes 7-qword (0x38 B) surface descriptors; qword[6] (+0x30) holds void **outCpuPtr. */
    const uintptr_t *entries = (const uintptr_t *)io->entries;
    for (uint32_t i = 0u; i < io->surfaceCount; ++i) {
        if (entries[i * 7u + 6u] == 0u) return GARNET_AVD_ERR_INVALID_ARG;
    }

    struct garnet_avd_surf_pool_slot *slot = &dp->surfPools[idx];
    if (slot->active) release_surf_pool_slot(slot);

    slot->poolType = io->poolType;
    slot->width = io->width;
    slot->height = io->height;
    slot->surfaceCount = io->surfaceCount;
    slot->bufferBytes = (size_t)bytes64;
    for (uint32_t i = 0u; i < io->surfaceCount; ++i) {
        void *mem = calloc(1u, slot->bufferBytes);
        if (!mem) {
            for (uint32_t j = 0u; j < i; ++j) {
                void **dstPtr = (void **)entries[j * 7u + 6u];
                *dstPtr = NULL;
            }
            release_surf_pool_slot(slot);
            return GARNET_AVD_ERR_ALLOC;
        }
        slot->buffers[i] = mem;
        void **dstPtr = (void **)entries[i * 7u + 6u];
        *dstPtr = mem;
    }
    slot->active = true;
    return GARNET_AVD_OK;
}

static int32_t avd_free_surface_pool(struct garnet_avd_data_path *dp, uint32_t poolType) {
    if (!dp) return GARNET_AVD_ERR_INVALID_ARG;
    const int idx = surf_pool_index_for_type(poolType);
    if (idx < 0) return GARNET_AVD_ERR_INVALID_ARG;
    release_surf_pool_slot(&dp->surfPools[idx]);
    return GARNET_AVD_OK;
}

static int32_t avd_schedule_commands(struct garnet_avd_data_path *dp,
                                     const struct garnet_avd_command_list *cmds,
                                     struct garnet_avd_command_token_list *outTokens) {
    if (!dp || !cmds || !outTokens || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (cmds->count != outTokens->count) return GARNET_AVD_ERR_INVALID_ARG;
    if (cmds->count > 0u && (!cmds->items || !outTokens->tokens)) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }

    struct garnet_avd_private *priv = dp->owner;
    /* Validate the entire batch (including codecParams pool refs) before dispatching any command. */
    for (uint32_t i = 0u; i < cmds->count; ++i) {
        const struct garnet_avd_command *cmd = cmds->items[i];
        if (!cmd || !cmd->mediaContext) return GARNET_AVD_ERR_INVALID_ARG;
        const enum garnet_avd_route route =
            garnet_avd_classify_route(cmd->domain, cmd->functionBit, priv->allowEncode);
        if (route == GARNET_AVD_ROUTE_REJECT) return GARNET_AVD_ERR_UNSUPPORTED;
        struct garnet_avd_media_ctx *ctx = (struct garnet_avd_media_ctx *)cmd->mediaContext;
        if (ctx < &dp->contexts[0] || ctx >= &dp->contexts[GARNET_AVD_MAX_CONTEXTS] || !ctx->active) {
            return GARNET_AVD_ERR_INVALID_ARG;
        }
        if (ctx->route != route) return GARNET_AVD_ERR_INVALID_ARG;

        uint32_t poolType = 0u, poolIdx = 0u;
        if (codec_params_pool_ref(route, cmd->codecParams, &poolType, &poolIdx)) {
            const int pSlot = pool_index_for_type(poolType);
            if (pSlot < 0 || !dp->bufPools[pSlot].active ||
                poolIdx >= dp->bufPools[pSlot].bufferCount) {
#ifdef __APPLE__
                const char *probeLog = getenv("GARNET_GVA_PROBE_LOG");
                if (probeLog && strcmp(probeLog, "1") == 0) {
                    fprintf(stderr,
                            "garnet-va-gva: probe invalid pool ref route=%u poolType=0x%x poolIdx=%u\n",
                            (unsigned)route, poolType, poolIdx);
                }
#endif
                return GARNET_AVD_ERR_INVALID_ARG;
            }
        }
    }
    if (cmds->count > 0u && !priv->backend.submit_command) return GARNET_AVD_ERR_UNSUPPORTED;

    for (uint32_t i = 0u; i < cmds->count; ++i) {
        const struct garnet_avd_command *cmd = cmds->items[i];
        const enum garnet_avd_route route =
            garnet_avd_classify_route(cmd->domain, cmd->functionBit, priv->allowEncode);
        struct garnet_avd_media_ctx *ctx = (struct garnet_avd_media_ctx *)cmd->mediaContext;

        const void *bitstreamData = NULL;
        uint32_t bitstreamBytes = 0u;
        uint32_t poolType = 0u, poolIdx = 0u;
        const bool hasPoolRef = codec_params_pool_ref(route, cmd->codecParams, &poolType, &poolIdx);
        if (hasPoolRef) {
            const int pSlot = pool_index_for_type(poolType);
            bitstreamData = dp->bufPools[pSlot].buffers[poolIdx];
            bitstreamBytes = dp->bufPools[pSlot].bufferSize;
        }

        struct garnet_va_gva_submit_desc sdesc = {
            .route = route,
            .backendContext = ctx->backendCtx,
            .codecParams = cmd->codecParams,
            .chainedOutput = cmd->chainedOutputCmd,
            .bitstreamData = bitstreamData,
            .bitstreamBytes = bitstreamBytes,
            .poolType = poolType,
            .poolIndex = poolIdx,
            .hasPoolRef = hasPoolRef,
        };
        uint64_t fence = 0ull;
        const int32_t rc = priv->backend.submit_command(priv->backend.userCtx,
                                                        priv->backendDev,
                                                        &sdesc,
                                                        &fence);
        if (rc != GARNET_AVD_OK) {
            for (uint32_t j = i; j < cmds->count; ++j) outTokens->tokens[j] = NULL;
            return rc;
        }

        struct garnet_avd_cmd_token *tok = &dp->tokens[dp->nextTokenSlot % GARNET_AVD_MAX_TOKENS];
        dp->nextTokenSlot = (dp->nextTokenSlot + 1u) % GARNET_AVD_MAX_TOKENS;
        tok->active = true;
        tok->fence = fence;
        tok->route = route;
        outTokens->tokens[i] = tok;
    }
    return GARNET_AVD_OK;
}

static int32_t avd_query_command_completion(struct garnet_avd_data_path *dp,
                                            struct garnet_avd_command_query_list *io) {
    if (!dp || !io || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->count > 0u && !io->items) return GARNET_AVD_ERR_INVALID_ARG;
    struct garnet_avd_private *priv = dp->owner;
    for (uint32_t i = 0u; i < io->count; ++i) {
        struct garnet_avd_command_query *q = &io->items[i];
        struct garnet_avd_cmd_token *tok = (struct garnet_avd_cmd_token *)q->token;
        if (!tok || tok < &dp->tokens[0] || tok >= &dp->tokens[GARNET_AVD_MAX_TOKENS] || !tok->active) {
            return GARNET_AVD_ERR_INVALID_ARG;
        }
        if (!priv->backend.query_fence) {
            q->outStatus = GARNET_AVD_CMD_STATUS_FAILED;
            q->outDetail = 4u;
            return GARNET_AVD_ERR_UNSUPPORTED;
        }
        uint32_t status = GARNET_AVD_CMD_STATUS_FAILED;
        const int32_t rc = priv->backend.query_fence(priv->backend.userCtx,
                                                     priv->backendDev,
                                                     tok->fence,
                                                     q->waitMode != 0u,
                                                     &status);
        q->outStatus = (rc == GARNET_AVD_OK) ? status : GARNET_AVD_CMD_STATUS_FAILED;
        q->outDetail = (q->outStatus == GARNET_AVD_CMD_STATUS_COMPLETE) ? 0u : 4u;
        if (q->outStatus == GARNET_AVD_CMD_STATUS_COMPLETE) tok->active = false;
    }
    return GARNET_AVD_OK;
}

static int32_t avd_set_function_parameter(struct garnet_avd_data_path *dp,
                                          const struct garnet_avd_function_param_list *in) {
    if (!dp || !in || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (in->count > 0u && !in->items) return GARNET_AVD_ERR_INVALID_ARG;
    for (uint32_t i = 0u; i < in->count; ++i) {
        const struct garnet_avd_function_param *p = &in->items[i];
        if (garnet_avd_classify_route(p->domain, p->functionBit, dp->owner->allowEncode) ==
            GARNET_AVD_ROUTE_REJECT) {
            return GARNET_AVD_ERR_UNSUPPORTED;
        }
    }
    return GARNET_AVD_OK;
}

static int32_t avd_get_function_parameter(struct garnet_avd_data_path *dp,
                                          struct garnet_avd_function_param_list *io) {
    if (!dp || !io || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->count > 0u && !io->items) return GARNET_AVD_ERR_INVALID_ARG;
    for (uint32_t i = 0u; i < io->count; ++i) {
        struct garnet_avd_function_param *p = &io->items[i];
        if (p->domain != GARNET_AVD_DOMAIN_DECODE || p->paramTag != GARNET_AVD_FPARAM_CAPS) {
            return GARNET_AVD_ERR_UNSUPPORTED;
        }
        if (p->functionBit != GARNET_AVD_DEC_H264 && p->functionBit != GARNET_AVD_DEC_HEVC) {
            return GARNET_AVD_ERR_UNSUPPORTED;
        }
        if (!p->paramData) return GARNET_AVD_ERR_INVALID_ARG;
        /* Matches AMDRadeonVADriver2 slot 14 (0x1c-byte decode capability payload). */
        uint32_t *out = (uint32_t *)p->paramData;
        out[0] = 64u;   /* min width */
        out[1] = 64u;   /* min height */
        out[2] = 4096u; /* max width */
        out[3] = 4096u; /* max height */
        out[4] = (p->functionBit == GARNET_AVD_DEC_HEVC) ? 10u : 8u;
        out[5] = 0u;
        out[6] = 0u;
    }
    return GARNET_AVD_OK;
}

static int32_t avd_set_driver_parameter(struct garnet_avd_data_path *dp,
                                        const struct garnet_avd_driver_param_list *in) {
    if (!dp || !in) return GARNET_AVD_ERR_INVALID_ARG;
    if (in->count > 0u && !in->items) return GARNET_AVD_ERR_INVALID_ARG;
    for (uint32_t i = 0u; i < in->count; ++i) {
        const uint32_t tag = in->items[i].tag;
        if (tag != 1u && tag != 7u && tag != 13u && tag != 0xffu) {
            return GARNET_AVD_ERR_UNSUPPORTED;
        }
    }
    return GARNET_AVD_OK;
}

static int32_t avd_get_driver_parameter(struct garnet_avd_data_path *dp,
                                        struct garnet_avd_driver_param_list *io) {
    if (!dp || !io || !dp->owner) return GARNET_AVD_ERR_INVALID_ARG;
    if (io->count > 0u && !io->items) return GARNET_AVD_ERR_INVALID_ARG;
    for (uint32_t i = 0u; i < io->count; ++i) {
        struct garnet_avd_driver_param *p = &io->items[i];
        switch (p->tag) {
        case GARNET_AVD_DPARAM_CAPS_TABLE:
            p->value = &dp->owner->capsTable;
            break;
        default:
            /* Fail closed on driver parameter tags whose output layouts are not yet verified. */
            return GARNET_AVD_ERR_UNSUPPORTED;
        }
    }
    return GARNET_AVD_OK;
}

__attribute__((visibility("default")))
int32_t AVD_CreateAVDAccelerator(struct garnet_avd_accelerator **outAccelerator,
                                 const struct garnet_avd_create_input *createInput,
                                 struct garnet_avd_driver_capability *outCapability) {
    if (!outAccelerator) return GARNET_AVD_ERR_INVALID_ARG;
    *outAccelerator = NULL;
    if (!createInput || !outCapability) return GARNET_AVD_ERR_INVALID_ARG;

    uint32_t service = 0u;
    if (!garnet_avd_validate_create_input(createInput, &service)) {
        return GARNET_AVD_ERR_INVALID_ARG;
    }

    struct garnet_va_gva_backend backend = garnet_active_backend();
    if (!backend.probe) return GARNET_AVD_ERR_UNSUPPORTED;

    struct garnet_gva_probe_state probeState;
    memset(&probeState, 0, sizeof(probeState));
    uint32_t rendererId = 0u;
    bool allowEncode = false;
    if (!backend.probe(backend.userCtx, service, &probeState, &rendererId, &allowEncode)) {
        return GARNET_AVD_ERR_UNSUPPORTED;
    }
    if (!garnet_avd_probe_ready(&probeState, rendererId, GARNET_AVD_VERIFIED_OS_MINOR_MAX)) {
        return GARNET_AVD_ERR_UNSUPPORTED;
    }

    void *backendDev = NULL;
    if (backend.open_device) {
        const int32_t rc = backend.open_device(backend.userCtx, service, &backendDev);
        if (rc != GARNET_AVD_OK) return rc;
    }

    struct garnet_avd_accelerator *accel =
        (struct garnet_avd_accelerator *)calloc(1, sizeof(*accel));
    struct garnet_avd_private *priv =
        (struct garnet_avd_private *)calloc(1, sizeof(*priv));
    if (!accel || !priv) {
        free(accel);
        free(priv);
        if (backend.close_device && backendDev) {
            backend.close_device(backend.userCtx, backendDev);
        }
        return GARNET_AVD_ERR_ALLOC;
    }

    priv->backend = backend;
    priv->service = service;
    priv->rendererId = rendererId;
    priv->allowEncode = allowEncode;
    priv->backendDev = backendDev;
    init_caps_table(priv);

    accel->driverPrivate = priv;
    accel->createDataPath = avd_create_data_path;
    accel->destroyDataPath = avd_destroy_data_path;
    accel->createMediaContexts = avd_create_media_contexts;
    accel->deleteMediaContexts = avd_delete_media_contexts;
    accel->getBufferPoolInfo = avd_get_buffer_pool_info;
    accel->allocateBufferPool = avd_allocate_buffer_pool;
    accel->freeBufferPool = avd_free_buffer_pool;
    accel->getSurfaceAlignment = avd_get_surface_alignment;
    accel->allocateSurfacePool = avd_allocate_surface_pool;
    accel->freeSurfacePool = avd_free_surface_pool;
    accel->scheduleCommands = avd_schedule_commands;
    accel->queryCommandCompletion = avd_query_command_completion;
    accel->setFunctionParameter = avd_set_function_parameter;
    accel->getFunctionParameter = avd_get_function_parameter;
    accel->setDriverParameter = avd_set_driver_parameter;
    accel->getDriverParameter = avd_get_driver_parameter;

    memset(outCapability, 0, sizeof(*outCapability));
    outCapability->rendererID = rendererId;
    outCapability->flags = 0u;
    outCapability->capsTable = &priv->capsTable;
    outCapability->apiVersion = GARNET_AVD_API_VERSION;
    memcpy(outCapability->driverName, GARNET_AVD_DRIVER_NAME, sizeof(outCapability->driverName));

    *outAccelerator = accel;
    return GARNET_AVD_OK;
}

__attribute__((visibility("default")))
int32_t AVD_DestroyAVDAccelerator(struct garnet_avd_accelerator *accelerator) {
    if (!accelerator) return GARNET_AVD_OK;
    struct garnet_avd_private *priv = (struct garnet_avd_private *)accelerator->driverPrivate;
    if (priv) {
        if (priv->backend.close_device && priv->backendDev) {
            priv->backend.close_device(priv->backend.userCtx, priv->backendDev);
        }
        free(priv);
    }
    free(accelerator);
    return GARNET_AVD_OK;
}
