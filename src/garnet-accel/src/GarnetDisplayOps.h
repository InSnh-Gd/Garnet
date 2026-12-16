/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Secondary display ops interface shared between Garnet.kext (hardware owner)
 * and GarnetAccel.kext (thin IOFramebuffer consumer). Byte-identical copies
 * live in src/garnet/src/GarnetDisplayOps.h and
 * src/garnet-accel/src/GarnetDisplayOps.h.
 *
 * Discovery: nub->callPlatformFunction(GARNET_DISP_FN_SYMBOL, false, &ops,
 * 0, 0, 0) returns kIOReturnSuccess and writes a pointer to a static const
 * struct GarnetDispOps table valid for the lifetime of Garnet.kext.
 */
#ifndef GARNET_DISPLAY_OPS_H
#define GARNET_DISPLAY_OPS_H

#include <stdint.h>

/* ---- Platform lookup symbol, nub properties, and table versioning ---- */
#define GARNET_DISP_FN_SYMBOL    "garnet.disp.ops"
#define GARNET_DISP_NUB_CLASS    "GarnetDisplayNub"
#define GARNET_DISP_INDEX_KEY    "GarnetDisplayIndex"
#define GARNET_DISP_ABI          3u
#define GARNET_DISP_ABI_MIN      1u
#define GARNET_DISP_ABI_MULTI    2u
#define GARNET_DISP_ABI_DYNAMIC  3u
#define GARNET_DISP_INDEX_MAX    4u
#define GARNET_DISP_OPS_MAGIC    0x444E5247u /* 'GRND' */
#define GARNET_DISP_OPS_MIN      72u

/* ---- Static ABI 1 geometry (display index 1 / OTG 2 / 2560x1440@59.95Hz) ---- */
#define GARNET_DISP_INDEX        1u
#define GARNET_DISP_OTG          2u
#define GARNET_DISP_DDC_LINE     3u
#define GARNET_DISP_W            2560u
#define GARNET_DISP_H            1440u
#define GARNET_DISP_PITCH        10240u
#define GARNET_DISP_FMT_ARGB8888 1u
#define GARNET_DISP_PIXHZ        241500000ull
#define GARNET_DISP_HTOTAL       2720ull
#define GARNET_DISP_VTOTAL       1481ull
#define GARNET_DISP_REFRESH1616  ((uint32_t)((GARNET_DISP_PIXHZ << 16) / (GARNET_DISP_HTOTAL * GARNET_DISP_VTOTAL)))
#define GARNET_DISP_BYTES        14745600ull
#define GARNET_DISP_EDID_BLOCKS  2u
#define GARNET_DISP_EDID_BYTES   256u

/* ---- Static ABI 2 geometry (display index 2 / OTG 1 / 1920x1080@60Hz) ---- */
#define GARNET_DISPA_INDEX       2u
#define GARNET_DISPA_OTG         1u
#define GARNET_DISPA_DDC_LINE    2u
#define GARNET_DISPA_W           1920u
#define GARNET_DISPA_H           1080u
#define GARNET_DISPA_PITCH       7680u
#define GARNET_DISPA_PIXHZ       148500000ull
#define GARNET_DISPA_HTOTAL      2200ull
#define GARNET_DISPA_VTOTAL      1125ull
#define GARNET_DISPA_REFRESH1616 0x3C0000u
#define GARNET_DISPA_BYTES       8294400ull
#define GARNET_DISP_INST_MONA    1u
#define GARNET_DISP_INST_MONB    2u

/* ---- Capability flags and trace event IDs ---- */
#define GARNET_DISP_F_DYNAMIC_GEOM (1u << 0)

#define GARNET_DTR_START_OK      1u
#define GARNET_DTR_START_REFUSED 2u
#define GARNET_DTR_POWER         3u
#define GARNET_DTR_ENABLE        4u
#define GARNET_DTR_SETMODE       5u

/* ---- Immutable display snapshot and ops function table ---- */
struct GarnetDispSnap {
    uint32_t index;
    uint32_t otg;
    uint32_t ddcLine;
    uint32_t w;
    uint32_t h;
    uint32_t pitchBytes;
    uint32_t fmt;
    uint32_t refresh1616;
    uint64_t pixHz;
    uint64_t aperPhys;
    uint64_t aperLen;
    uint64_t mcA;
    uint64_t mcB;
    uint32_t edidLen;
    uint8_t  edid[256];
};

struct GarnetDispOps {
    uint32_t magic;
    uint32_t abi;
    uint32_t size;
    uint32_t kext_build;
    uint32_t flags;
    uint32_t rsv;
    int  (*snapshot)(void *nub, struct GarnetDispSnap *out);
    int  (*power)(void *nub, uint32_t state);
    void (*trace)(uint32_t ev, uint64_t a, uint64_t b);
    void *flip;
    void *flip_status;
    void *vbl_sample;
};

#ifdef __cplusplus
static_assert(sizeof(struct GarnetDispSnap) == 336, "GarnetDispSnap size");
static_assert(__builtin_offsetof(struct GarnetDispSnap, edidLen) == 72, "GarnetDispSnap.edidLen");
static_assert(__builtin_offsetof(struct GarnetDispSnap, edid) == 76, "GarnetDispSnap.edid");
static_assert(sizeof(struct GarnetDispOps) == GARNET_DISP_OPS_MIN, "GarnetDispOps size");
static_assert(__builtin_offsetof(struct GarnetDispOps, snapshot) == 24, "GarnetDispOps.snapshot");
static_assert(__builtin_offsetof(struct GarnetDispOps, flip) == 48, "GarnetDispOps.flip");
#else
_Static_assert(sizeof(struct GarnetDispSnap) == 336, "GarnetDispSnap size");
_Static_assert(sizeof(struct GarnetDispOps) == GARNET_DISP_OPS_MIN, "GarnetDispOps size");
#endif

/* ---- Per-index static geometry lookup ---- */
struct GarnetDispGeom {
    uint32_t index;
    uint32_t inst;
    uint32_t otg;
    uint32_t ddcLine;
    uint32_t w;
    uint32_t h;
    uint32_t pitchBytes;
    uint32_t fmt;
    uint32_t refresh1616;
    uint64_t pixHz;
    uint64_t aperLen;
};

static inline int garnetdisp_geom_for_index(uint32_t idx, struct GarnetDispGeom *out)
{
    if (!out) {
        return 0;
    }
    if (idx == GARNET_DISP_INDEX) {
        out->index       = GARNET_DISP_INDEX;
        out->inst        = GARNET_DISP_INST_MONB;
        out->otg         = GARNET_DISP_OTG;
        out->ddcLine     = GARNET_DISP_DDC_LINE;
        out->w           = GARNET_DISP_W;
        out->h           = GARNET_DISP_H;
        out->pitchBytes  = GARNET_DISP_PITCH;
        out->fmt         = GARNET_DISP_FMT_ARGB8888;
        out->refresh1616 = GARNET_DISP_REFRESH1616;
        out->pixHz       = GARNET_DISP_PIXHZ;
        out->aperLen     = GARNET_DISP_BYTES;
        return 1;
    }
    if (idx == GARNET_DISPA_INDEX) {
        out->index       = GARNET_DISPA_INDEX;
        out->inst        = GARNET_DISP_INST_MONA;
        out->otg         = GARNET_DISPA_OTG;
        out->ddcLine     = GARNET_DISPA_DDC_LINE;
        out->w           = GARNET_DISPA_W;
        out->h           = GARNET_DISPA_H;
        out->pitchBytes  = GARNET_DISPA_PITCH;
        out->fmt         = GARNET_DISP_FMT_ARGB8888;
        out->refresh1616 = GARNET_DISPA_REFRESH1616;
        out->pixHz       = GARNET_DISPA_PIXHZ;
        out->aperLen     = GARNET_DISPA_BYTES;
        return 1;
    }
    return 0;
}

static inline uint32_t garnetdisp_index_for_inst(uint32_t inst)
{
    if (inst == GARNET_DISP_INST_MONB) {
        return GARNET_DISP_INDEX;
    }
    if (inst == GARNET_DISP_INST_MONA) {
        return GARNET_DISPA_INDEX;
    }
    return 0u;
}

/* ---- Display publish status codes ---- */
#define GARNET_FBP_OK              0u
#define GARNET_FBP_BAD_ARG         1u
#define GARNET_FBP_OFF             2u
#define GARNET_FBP_NO_DEVICE       3u
#define GARNET_FBP_BUSY            4u
#define GARNET_FBP_NOT_HELD        5u
#define GARNET_FBP_EXISTS          6u
#define GARNET_FBP_PIPE_ADOPTED    7u
#define GARNET_FBP_WS_OPEN         8u
#define GARNET_FBP_GATE            9u
#define GARNET_FBP_EDID_READ       10u
#define GARNET_FBP_EDID_BAD        11u
#define GARNET_FBP_EDID_MISMATCH   12u
#define GARNET_FBP_APERTURE        13u
#define GARNET_FBP_SNAPSHOT        14u
#define GARNET_FBP_PUBLISH_FAILED  15u
#define GARNET_FBP_METAL_NUB       16u
#define GARNET_FBP_COUNT           17u

static inline const char *garnetdisp_fbp_name(uint32_t code)
{
    switch (code) {
    case GARNET_FBP_OK:             return "ok";
    case GARNET_FBP_BAD_ARG:        return "invalid display instance";
    case GARNET_FBP_OFF:            return "secondary framebuffer disabled";
    case GARNET_FBP_NO_DEVICE:      return "display hardware not bound";
    case GARNET_FBP_BUSY:           return "display operation busy";
    case GARNET_FBP_NOT_HELD:       return "secondary plane not held";
    case GARNET_FBP_EXISTS:         return "display nub already published";
    case GARNET_FBP_PIPE_ADOPTED:   return "display pipe adopted by accelerator";
    case GARNET_FBP_WS_OPEN:        return "windowserver native session active";
    case GARNET_FBP_GATE:           return "live plane gate check failed";
    case GARNET_FBP_EDID_READ:      return "edid ddc read failed";
    case GARNET_FBP_EDID_BAD:       return "edid header or checksum invalid";
    case GARNET_FBP_EDID_MISMATCH:  return "edid mismatch against primary registry";
    case GARNET_FBP_APERTURE:       return "aperture misaligned or outside bar0";
    case GARNET_FBP_SNAPSHOT:       return "display snapshot validation failed";
    case GARNET_FBP_PUBLISH_FAILED: return "display nub publish failed";
    case GARNET_FBP_METAL_NUB:      return "accelerator already published";
    default:                        return "unknown";
    }
}

/* ---- Shared ops-table, EDID, and snapshot validators ---- */
#define GARNET_DOV_OK      0u
#define GARNET_DOV_NULL    1u
#define GARNET_DOV_MAGIC   2u
#define GARNET_DOV_ABI     3u
#define GARNET_DOV_SIZE    4u
#define GARNET_DOV_MISSING 5u

static inline uint32_t garnetdisp_ops_check(const struct GarnetDispOps *ops)
{
    if (!ops) {
        return GARNET_DOV_NULL;
    }
    if (ops->magic != GARNET_DISP_OPS_MAGIC) {
        return GARNET_DOV_MAGIC;
    }
    if (ops->abi < GARNET_DISP_ABI_MIN) {
        return GARNET_DOV_ABI;
    }
    if (ops->size < GARNET_DISP_OPS_MIN) {
        return GARNET_DOV_SIZE;
    }
    if (!ops->snapshot || !ops->power) {
        return GARNET_DOV_MISSING;
    }
    return GARNET_DOV_OK;
}

static inline uint32_t garnetdisp_ops_check_for(const struct GarnetDispOps *ops, uint32_t idx)
{
    const uint32_t base = garnetdisp_ops_check(ops);
    if (base != GARNET_DOV_OK) {
        return base;
    }
    if (idx == GARNET_DISP_INDEX) {
        return GARNET_DOV_OK;
    }
    if (idx == GARNET_DISPA_INDEX) {
        return (ops->abi >= GARNET_DISP_ABI_MULTI) ? GARNET_DOV_OK : GARNET_DOV_ABI;
    }
    if (idx >= 3u && idx <= GARNET_DISP_INDEX_MAX) {
        return (ops->abi >= GARNET_DISP_ABI_DYNAMIC) ? GARNET_DOV_OK : GARNET_DOV_ABI;
    }
    return GARNET_DOV_ABI;
}

static inline int garnetdisp_edid_sum_ok(const uint8_t *blk)
{
    uint32_t acc = 0u;
    for (unsigned i = 0u; i < 128u; ++i) {
        acc += blk[i];
    }
    return (acc & 0xFFu) == 0u;
}

static inline int garnetdisp_edid_header_ok(const uint8_t *blk)
{
    static const uint8_t kHdr[8] = { 0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u };
    for (unsigned i = 0u; i < 8u; ++i) {
        if (blk[i] != kHdr[i]) {
            return 0;
        }
    }
    return 1;
}

#define GARNET_DSV_OK       0u
#define GARNET_DSV_NULL     1u
#define GARNET_DSV_INDEX    2u
#define GARNET_DSV_GEOMETRY 3u
#define GARNET_DSV_APERTURE 4u
#define GARNET_DSV_MC       5u
#define GARNET_DSV_EDID_LEN 6u
#define GARNET_DSV_EDID_SUM 7u
#define GARNET_DSV_EDID_HDR 8u

static inline uint32_t garnetdisp_snap_valid(const struct GarnetDispSnap *snap)
{
    struct GarnetDispGeom expected;
    if (!snap) {
        return GARNET_DSV_NULL;
    }
    if (!garnetdisp_geom_for_index(snap->index, &expected)) {
        return GARNET_DSV_INDEX;
    }
    if (snap->otg != expected.otg ||
        snap->ddcLine != expected.ddcLine ||
        snap->w != expected.w ||
        snap->h != expected.h ||
        snap->pitchBytes != expected.pitchBytes ||
        snap->fmt != expected.fmt ||
        snap->refresh1616 != expected.refresh1616 ||
        snap->pixHz != expected.pixHz ||
        snap->aperLen != expected.aperLen) {
        return GARNET_DSV_GEOMETRY;
    }
    if (snap->aperPhys == 0ull ||
        (snap->aperPhys & 0xFFFFull) != 0ull ||
        snap->aperPhys + snap->aperLen < snap->aperPhys) {
        return GARNET_DSV_APERTURE;
    }
    if (snap->mcA == 0ull || (snap->mcA & 0xFFFFull) != 0ull ||
        snap->mcB == 0ull || (snap->mcB & 0xFFFFull) != 0ull ||
        snap->mcA == snap->mcB) {
        return GARNET_DSV_MC;
    }
    if (snap->edidLen != GARNET_DISP_EDID_BYTES) {
        return GARNET_DSV_EDID_LEN;
    }
    if (!garnetdisp_edid_header_ok(snap->edid)) {
        return GARNET_DSV_EDID_HDR;
    }
    if (!garnetdisp_edid_sum_ok(snap->edid) || !garnetdisp_edid_sum_ok(snap->edid + 128u)) {
        return GARNET_DSV_EDID_SUM;
    }
    return GARNET_DSV_OK;
}

static inline uint32_t garnetdisp_snap_valid_dynamic(const struct GarnetDispSnap *snap)
{
    if (!snap) {
        return GARNET_DSV_NULL;
    }
    if (snap->index < 1u || snap->index > GARNET_DISP_INDEX_MAX) {
        return GARNET_DSV_INDEX;
    }
    if (snap->otg >= 4u || snap->ddcLine >= 6u) {
        return GARNET_DSV_GEOMETRY;
    }
    if (snap->w < 640u || snap->w > 7680u || snap->h < 480u || snap->h > 4320u) {
        return GARNET_DSV_GEOMETRY;
    }
    if (snap->fmt != GARNET_DISP_FMT_ARGB8888) {
        return GARNET_DSV_GEOMETRY;
    }
    if (snap->pitchBytes < snap->w * 4u || (snap->pitchBytes & 3u) != 0u || snap->pitchBytes > 65536u) {
        return GARNET_DSV_GEOMETRY;
    }
    if (snap->refresh1616 < (24u << 16) || snap->refresh1616 > (360u << 16)) {
        return GARNET_DSV_GEOMETRY;
    }
    if (snap->pixHz < 25000000ull || snap->pixHz > 2400000000ull) {
        return GARNET_DSV_GEOMETRY;
    }
    {
        const uint64_t frameBytes = (uint64_t)snap->pitchBytes * (uint64_t)snap->h;
        if (snap->aperLen < frameBytes || snap->aperLen > (256ull << 20)) {
            return GARNET_DSV_GEOMETRY;
        }
    }
    if (snap->aperPhys == 0ull ||
        (snap->aperPhys & 0xFFFFull) != 0ull ||
        snap->aperPhys + snap->aperLen < snap->aperPhys) {
        return GARNET_DSV_APERTURE;
    }
    if (snap->mcA == 0ull || (snap->mcA & 0xFFFFull) != 0ull ||
        snap->mcB == 0ull || (snap->mcB & 0xFFFFull) != 0ull ||
        snap->mcA == snap->mcB) {
        return GARNET_DSV_MC;
    }
    if (snap->edidLen != 128u && snap->edidLen != GARNET_DISP_EDID_BYTES) {
        return GARNET_DSV_EDID_LEN;
    }
    if (!garnetdisp_edid_header_ok(snap->edid)) {
        return GARNET_DSV_EDID_HDR;
    }
    if (!garnetdisp_edid_sum_ok(snap->edid)) {
        return GARNET_DSV_EDID_SUM;
    }
    if (snap->edidLen == GARNET_DISP_EDID_BYTES && !garnetdisp_edid_sum_ok(snap->edid + 128u)) {
        return GARNET_DSV_EDID_SUM;
    }
    return GARNET_DSV_OK;
}

static inline uint32_t garnetdisp_snap_valid_for_ops(const struct GarnetDispOps *ops,
                                                     const struct GarnetDispSnap *snap)
{
    if (ops && ops->abi >= GARNET_DISP_ABI_DYNAMIC &&
        (ops->flags & GARNET_DISP_F_DYNAMIC_GEOM) != 0u) {
        return garnetdisp_snap_valid_dynamic(snap);
    }
    return garnetdisp_snap_valid(snap);
}

/* ---- Optional persistent-slot platform functions (preserves GarnetDispOps ABI 3) ---- */
#define GARNET_DISP_FN_STATE     "garnet.disp.state-v1"
#define GARNET_DISP_FN_GAMMA     "garnet.disp.gamma-v1"
#define GARNET_DISP_FN_IRQ       "garnet.disp.irq-v1"
#define GARNET_DISP_FN_VBL_IRQ   "garnet.disp.vbl-irq-v1"
#define GARNET_DISP_STARTED_KEY  "Garnet,FramebufferStarted"
#define GARNET_DISP_STATE_ABI    1u

#define GARNET_DISP_GAMMA_TABLE  0u
#define GARNET_DISP_GAMMA_CLUT   1u

struct GarnetDispState {
    uint32_t abi;
    uint32_t online;
    uint64_t generation;
    uint64_t offlineAperPhys;
    uint64_t offlineAperLen;
    struct GarnetDispSnap snap;
};

struct GarnetDispGammaReq {
    uint32_t kind;         /* GARNET_DISP_GAMMA_TABLE or GARNET_DISP_GAMMA_CLUT */
    uint32_t channelCount;
    uint32_t dataCount;
    uint32_t dataWidth;
    uint32_t clutIndex;
    uint32_t clutOptions;
    const void *data;
};

typedef void (*GarnetDispIrqProc)(void *target, void *ref);

struct GarnetDispIrqReg {
    uint32_t action;       /* 0 = unregister, 1 = register, 2 = set state */
    uint32_t enabled;
    GarnetDispIrqProc proc;
    void *target;
    void *ref;
};

/* ---- Optional multi-mode, high-refresh, HiDPI & HDR10 platform function ---- */
#define GARNET_DISP_FN_MODES          "garnet.disp.modes-v1"
#define GARNET_DISP_MODES_ABI         1u

#define GARNET_DISP_MODE_OP_COUNT     1u
#define GARNET_DISP_MODE_OP_LIST      2u
#define GARNET_DISP_MODE_OP_INFO      3u
#define GARNET_DISP_MODE_OP_PIXEL     4u
#define GARNET_DISP_MODE_OP_CURRENT   5u
#define GARNET_DISP_MODE_OP_SET       6u
#define GARNET_DISP_MODE_OP_TIMING    7u
#define GARNET_DISP_MODE_OP_VALIDATE  8u
#define GARNET_DISP_MODE_OP_INSTALL   9u
#define GARNET_DISP_MODE_OP_CONN_GET  10u
#define GARNET_DISP_MODE_OP_CONN_SET  11u
#define GARNET_DISP_MODE_OP_PROPS     12u

#define GARNET_DISP_CAP_ALLOW_30BIT   (1u << 0)
#define GARNET_DISP_CAP_TIMING_RANGE  (1u << 1)
#define GARNET_DISP_CAP_SCALER        (1u << 2)
#define GARNET_DISP_CAP_HDR10         (1u << 3)

struct GarnetDispModeInfo {
    uint32_t nominalWidth;
    uint32_t nominalHeight;
    uint32_t refresh1616;
    int32_t  maxDepthIndex;
    uint32_t flags;
    uint16_t imageWidth;
    uint16_t imageHeight;
};

struct GarnetDispPixelInfo {
    uint32_t bytesPerRow;
    uint32_t bytesPerPlane;
    uint32_t bitsPerPixel;
    uint32_t pixelType;
    uint32_t componentCount;
    uint32_t bitsPerComponent;
    uint32_t componentMasks[3];
    uint32_t flags;
    uint32_t activeWidth;
    uint32_t activeHeight;
    char     pixelFormat[64];
};

struct GarnetDispCapsProps {
    uint32_t hasTimingRange;
    uint32_t hasScaler;
    uint32_t allow30Bit;
    uint32_t edidLen;
    uint8_t  timingRange[312];
    uint8_t  scalerInfo[48];
    uint8_t  edid[256];
};

struct GarnetDispModeReq {
    uint32_t abi;
    uint32_t op;
    int32_t  modeId;
    int32_t  depth;
    int32_t  aperture;
    uint32_t attr;
    uint32_t flags;
    uint32_t count;
    uint32_t outCount;
    uint32_t rsv;
    uint64_t value;
    void    *buf;
    uint64_t bufLen;
    void    *outObj;
};

#ifdef __cplusplus
static_assert(sizeof(struct GarnetDispModeInfo) == 24, "GarnetDispModeInfo size");
static_assert(sizeof(struct GarnetDispCapsProps) == 632, "GarnetDispCapsProps size");
#else
_Static_assert(sizeof(struct GarnetDispModeInfo) == 24, "GarnetDispModeInfo size");
_Static_assert(sizeof(struct GarnetDispCapsProps) == 632, "GarnetDispCapsProps size");
#endif

/* ---- Optional secondary DDC/CI + I2C framebuffer lifecycle platform function ---- */
#define GARNET_DISP_FN_DDC            "garnet.disp.ddc-v1"
#define GARNET_DISP_DDC_ABI           1u

#define GARNET_DISP_DDC_OP_ATTACH_FB  1u /* obj = GarnetFramebuffer* (IOService*) */
#define GARNET_DISP_DDC_OP_DETACH_FB  2u /* obj = GarnetFramebuffer* (IOService*) */
#define GARNET_DISP_DDC_OP_I2C_REQ    3u /* bus = I2C bus index, obj = IOI2CRequest* */

struct GarnetDispDdcReq {
    uint32_t abi;
    uint32_t op;
    uint32_t bus;
    uint32_t flags;
    void    *obj;
};

#ifdef __cplusplus
static_assert(sizeof(struct GarnetDispDdcReq) == 24, "GarnetDispDdcReq size");
#else
_Static_assert(sizeof(struct GarnetDispDdcReq) == 24, "GarnetDispDdcReq size");
#endif

/* ---- Optional secondary DCN hardware cursor platform function ---- */
#define GARNET_DISP_FN_CURSOR          "garnet.disp.cursor-v1"
#define GARNET_DISP_CURSOR_ABI         1u

#define GARNET_DISP_CURSOR_OP_QUERY    1u /* out: flags bit0 = GARNET_DISP_CURSOR_CAP_READY */
#define GARNET_DISP_CURSOR_OP_IMAGE    2u /* in: width, height, hotX, hotY, data (ARGB8888), dataBytes */
#define GARNET_DISP_CURSOR_OP_STATE    3u /* in: x, y, visible */
#define GARNET_DISP_CURSOR_OP_CLEAR    4u /* hide + invalidate cached cursor image */

#define GARNET_DISP_CURSOR_CAP_READY   (1u << 0)

struct GarnetDispCursorReq {
    uint32_t    abi;
    uint32_t    op;
    uint32_t    width;
    uint32_t    height;
    uint32_t    hotX;
    uint32_t    hotY;
    int32_t     x;
    int32_t     y;
    uint32_t    visible;
    uint32_t    flags;
    const void *data;
    uint64_t    dataBytes;
};

#ifdef __cplusplus
static_assert(sizeof(struct GarnetDispCursorReq) == 56, "GarnetDispCursorReq size");
#else
_Static_assert(sizeof(struct GarnetDispCursorReq) == 56, "GarnetDispCursorReq size");
#endif

#endif /* GARNET_DISPLAY_OPS_H */
