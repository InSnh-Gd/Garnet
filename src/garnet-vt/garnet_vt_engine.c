#include "garnet_vt_engine.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_vt_gate.h"
#include "garnet_vt_h264.h"
#include "garnet_vt_h264_encode.h"
#include "garnet_vt_h265.h"
#include "garnet_vt_h265_encode.h"
#include "garnet_vt_pipeline.h"

#define GARNET_VT_ENGINE_MAX_SLICES 4096u
#define GARNET_VT_ENGINE_MAX_SAMPLE (32u << 20)
#define GARNET_VT_ENGINE_ENC_BS_MIN (4u << 20)
#define GARNET_VT_NATIVE_FENCE_BIT  (1ull << 63)

/* ---------- Shared Decode Engine (H.264 / HEVC) ---------- */

struct garnet_vt_decode_engine {
    struct garnet_vt_shared_device *sharedOwner;
    struct garnet_video_device handles;
    struct garnet_vcn5_session *nativeSession;
    enum garnet_vcn5_fallback_reason fallbackReason;
    bool nativeActive;
    bool nativeDecodedAny;
    bool hasVulkanFallback;
    uint32_t fourcc;
    uint32_t bitDepth;
    bool fullRange;
    VkExtent2D coded;
    VkFormat pixelFormat;
    uint64_t defaultBudgetNs;
    struct garnet_vt_profile profile;
    struct garnet_vt_session video;
    struct garnet_vt_h264_parameters h264;
    struct garnet_vt_h264_dpb h264Dpb;
    struct garnet_vt_h265_parameters h265;
    struct garnet_vt_h265_dpb h265Dpb;
    struct garnet_vt_dpb_image dpb;
    struct garnet_vt_import_device imports;
    struct garnet_vt_ring ring;
    pthread_mutex_t lock;
    bool lockInit;
    bool importLockInit;
    bool sessionReady;
    bool nativeParamsReady;
    bool dpbInitialized;
    bool poisoned;
    uint64_t lastRetiredFence;
    uint64_t failedFence;
    uint32_t sliceOffsets[GARNET_VT_ENGINE_MAX_SLICES];
};

struct native_surface_writeback {
    void (*release)(const void *owner);
    void *(*lockSurface)(const void *owner, bool readOnly);
    void (*unlockSurface)(const void *owner, bool readOnly);
    const void *owner;
    struct garnet_vt_layout layout;
};

static bool native_writeback_surface_cb(void *cb_ctx, const uint8_t *src_plane,
                                        uint32_t width, uint32_t height,
                                        uint32_t y_pitch, uint32_t uv_pitch,
                                        uint32_t chroma_offset, uint32_t bit_depth) {
    struct native_surface_writeback *wb = (struct native_surface_writeback *)cb_ctx;
    const uint32_t sampleBytes = (bit_depth >= 10u) ? 2u : 1u;
    const uint32_t copyW = wb->layout.width && wb->layout.width < width ? wb->layout.width : width;
    const uint32_t copyH = wb->layout.height && wb->layout.height < height ? wb->layout.height : height;
    struct garnet_vt_layout layout = wb->layout;
    layout.width = copyW;
    layout.height = copyH;
    struct garnet_vt_plane planes[2];
    if (garnet_vt_planes(&layout, planes) != 2u || planes[0].element != sampleBytes)
        return false;

    uint8_t *dst_base = wb->lockSurface(wb->owner, false);
    if (!dst_base) return false;
    const size_t srcPitch[] = { (size_t)y_pitch * sampleBytes, (size_t)uv_pitch * 2u * sampleBytes };
    const uint8_t *src[] = { src_plane, src_plane + chroma_offset };
    for (unsigned i = 0; i < 2u; ++i) {
        const struct garnet_vt_plane *p = &planes[i];
        uint8_t *dst = dst_base + layout.offset[i];
        for (uint32_t r = 0; r < p->height; ++r)
            memcpy(dst + (size_t)r * layout.pitch[i], src[i] + (size_t)r * srcPitch[i], (size_t)p->rowBytes);
    }

    if (wb->unlockSurface) wb->unlockSurface(wb->owner, false);
    return true;
}

static void native_release_surface_cb(void *cb_ctx) {
    struct native_surface_writeback *wb = (struct native_surface_writeback *)cb_ctx;
    if (!wb) return;
    if (wb->release && wb->owner) wb->release(wb->owner);
    free(wb);
}

static void decode_engine_latch_fallback_locked(struct garnet_vt_decode_engine *eng,
                                                enum garnet_vcn5_fallback_reason reason) {
    if (eng->nativeSession) {
        garnet_vcn5_session_close(eng->nativeSession);
        eng->nativeSession = NULL;
    }
    eng->nativeActive = false;
    if (eng->fallbackReason == GARNET_VCN5_FALLBACK_NONE) {
        eng->fallbackReason = reason;
    }
    if (eng->nativeDecodedAny) {
        if (eng->fourcc == 'avc1') {
            memset(&eng->h264Dpb, 0, sizeof(eng->h264Dpb));
        } else {
            memset(&eng->h265Dpb, 0, sizeof(eng->h265Dpb));
        }
        eng->nativeDecodedAny = false;
    }
}

static enum garnet_vcn5_fallback_reason fallback_reason_for_vcn5_status(enum garnet_vcn5_status st,
                                                                        bool is_wait) {
    if (st == GARNET_VCN5_ERR_TIMEOUT) return GARNET_VCN5_FALLBACK_TIMEOUT;
    if (st == GARNET_VCN5_ERR_DISABLED) return GARNET_VCN5_FALLBACK_ENV_DISABLED;
    if (st == GARNET_VCN5_ERR_ABI_MISMATCH) return GARNET_VCN5_FALLBACK_ABI_MISMATCH;
    if (st == GARNET_VCN5_ERR_NO_CAP) return GARNET_VCN5_FALLBACK_NO_CAP_MULTI_SUBMIT;
    if (st == GARNET_VCN5_ERR_UNSUPPORTED_PROFILE) return GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE;
    return is_wait ? GARNET_VCN5_FALLBACK_WAIT_ERROR : GARNET_VCN5_FALLBACK_SUBMIT_ERROR;
}

static bool init_import_device_from_handles(const struct garnet_video_device *handles,
                                            const struct garnet_vt_surface_ops *ops,
                                            struct garnet_vt_import_device *imports) {
    memset(imports, 0, sizeof(*imports));
    PFN_vkGetPhysicalDeviceProperties2 query = (PFN_vkGetPhysicalDeviceProperties2)
        handles->getInstanceProcAddr(handles->instance, "vkGetPhysicalDeviceProperties2");
    if (!query) return false;
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
    };
    VkPhysicalDeviceProperties2 props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &host,
    };
    query(handles->physicalDevice, &props);
    if (!garnet_vt_import_size(1, host.minImportedHostPointerAlignment)) return false;

    imports->instance = handles->instance;
    imports->physicalDevice = handles->physicalDevice;
    imports->device = handles->device;
    imports->instanceProc = handles->getInstanceProcAddr;
    imports->proc = handles->getDeviceProcAddr;
    imports->alignment = host.minImportedHostPointerAlignment;
    if (ops) {
        imports->retain = ops->retain;
        imports->release = ops->release;
        imports->lockSurface = ops->lockSurface;
        imports->unlockSurface = ops->unlockSurface;
    }
    return pthread_mutex_init(&imports->lock, NULL) == 0;
}

static void decode_slot_completed(void *ctx, struct garnet_vt_ring_slot *slot, VkResult retireResult) {
    struct garnet_vt_decode_engine *eng = ctx;
    if (retireResult == VK_SUCCESS) {
        if (slot->fenceId > eng->lastRetiredFence)
            eng->lastRetiredFence = slot->fenceId;
        return;
    }
    eng->poisoned = true;
    if (!eng->failedFence || slot->fenceId < eng->failedFence)
        eng->failedFence = slot->fenceId;
    if (slot->targetDpbSlot >= 0) {
        if (eng->fourcc == 'avc1') garnet_vt_h264_dpb_clear_slot(&eng->h264Dpb, slot->targetDpbSlot);
        else garnet_vt_h265_dpb_clear_slot(&eng->h265Dpb, slot->targetDpbSlot);
    }
}

static bool decode_engine_poll_wedged(void *session) {
    struct garnet_vt_decode_engine *eng = session;
    return garnet_vt_ring_try_retire_all(&eng->ring, &eng->imports, decode_slot_completed, eng);
}

static void decode_engine_free_now(void *session) {
    struct garnet_vt_decode_engine *eng = session;
    if (!eng) return;
    if (eng->nativeSession) {
        garnet_vcn5_session_close(eng->nativeSession);
        eng->nativeSession = NULL;
    }
    eng->nativeActive = false;
    const struct garnet_video_device *dev = &eng->handles;
    if (eng->hasVulkanFallback) {
        garnet_vt_ring_destroy(dev, &eng->ring);
        garnet_vt_destroy_dpb(dev, &eng->dpb);
        garnet_vt_destroy_session(dev, &eng->video);
    }
    if (eng->importLockInit) {
        garnet_vt_import_purge(&eng->imports);
        pthread_mutex_destroy(&eng->imports.lock);
    }
    if (eng->lockInit) pthread_mutex_destroy(&eng->lock);
    struct garnet_vt_shared_device *owner = eng->sharedOwner;
    free(eng);
    garnet_vt_release_shared_device(owner);
}

static VkResult setup_h264_decode_session_from_params(struct garnet_vt_decode_engine *eng) {
    VkResult res = garnet_vt_h264_decode_session(&eng->handles, &eng->h264, &eng->video);
    if (res != VK_SUCCESS) return res;
    const uint32_t count = eng->h264.spsCount ? eng->h264.spsCount : 1u;
    StdVideoH264ProfileIdc profileIdc = eng->h264.spsList[0].profile_idc;
    VkExtent2D extent = {0, 0};
    uint32_t layers = 2u;
    for (uint32_t i = 0; i < count; ++i) {
        const StdVideoH264SequenceParameterSet *cur = &eng->h264.spsList[i];
        if (cur->profile_idc > profileIdc) profileIdc = cur->profile_idc;
        const uint32_t cw = (cur->pic_width_in_mbs_minus1 + 1u) * 16u;
        const uint32_t ch = (cur->pic_height_in_map_units_minus1 + 1u) * 16u;
        if (cw > extent.width) extent.width = cw;
        if (ch > extent.height) extent.height = ch;
        const uint32_t dpbSlots = cur->max_num_ref_frames + 1u;
        if (dpbSlots > layers) layers = dpbSlots;
    }
    if (layers > 17u) layers = 17u;
    res = garnet_vt_init_profile(&eng->profile, 'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                 VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, profileIdc, false);
    if (res == VK_SUCCESS)
        res = garnet_vt_create_dpb(&eng->handles, &eng->profile.info, extent, eng->pixelFormat, layers, false, &eng->dpb);
    if (res != VK_SUCCESS) {
        garnet_vt_destroy_dpb(&eng->handles, &eng->dpb);
        garnet_vt_destroy_session(&eng->handles, &eng->video);
        return res;
    }
    eng->coded = extent;
    eng->sessionReady = true;
    eng->dpbInitialized = false;
    return VK_SUCCESS;
}

static VkResult setup_h264_decode_session(struct garnet_vt_decode_engine *eng,
                                          const uint8_t *const *spsNals, const size_t *spsSizes, size_t spsCount,
                                          const uint8_t *const *ppsNals, const size_t *ppsSizes, size_t ppsCount) {
    VkResult res = garnet_vt_h264_parameters_init_many(&eng->h264, spsNals, spsSizes, spsCount,
                                                       ppsNals, ppsSizes, ppsCount);
    if (res != VK_SUCCESS) return res;
    eng->nativeParamsReady = true;
    return setup_h264_decode_session_from_params(eng);
}

static VkResult setup_h265_decode_session_from_params(struct garnet_vt_decode_engine *eng) {
    VkResult res = garnet_vt_h265_decode_session(&eng->handles, &eng->h265, &eng->video);
    if (res != VK_SUCCESS) return res;
    const uint32_t count = eng->h265.spsCount ? eng->h265.spsCount : 1u;
    VkExtent2D extent = {0, 0};
    uint32_t layers = 2u;
    for (uint32_t i = 0; i < count; ++i) {
        const StdVideoH265SequenceParameterSet *cur = &eng->h265.spsList[i];
        if (cur->pic_width_in_luma_samples > extent.width) extent.width = cur->pic_width_in_luma_samples;
        if (cur->pic_height_in_luma_samples > extent.height) extent.height = cur->pic_height_in_luma_samples;
        const uint32_t dpbSlots = 1u + eng->h265.spsBufferings[i].max_dec_pic_buffering_minus1[cur->sps_max_sub_layers_minus1];
        if (dpbSlots > layers) layers = dpbSlots;
    }
    if (layers > 17u) layers = 17u;
    eng->bitDepth = eng->video.bitDepth ? eng->video.bitDepth : eng->bitDepth;
    eng->pixelFormat = eng->bitDepth == 10u ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16
                                            : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    res = garnet_vt_init_profile(&eng->profile, 'hvc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                 VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, eng->bitDepth,
                                 STD_VIDEO_H264_PROFILE_IDC_INVALID, false);
    if (res == VK_SUCCESS)
        res = garnet_vt_create_dpb(&eng->handles, &eng->profile.info, extent, eng->pixelFormat, layers, false, &eng->dpb);
    if (res != VK_SUCCESS) {
        garnet_vt_destroy_dpb(&eng->handles, &eng->dpb);
        garnet_vt_destroy_session(&eng->handles, &eng->video);
        return res;
    }
    eng->coded = extent;
    eng->sessionReady = true;
    eng->dpbInitialized = false;
    return VK_SUCCESS;
}

static VkResult setup_h265_decode_session(struct garnet_vt_decode_engine *eng,
                                          const uint8_t *const *vpsNals, const size_t *vpsSizes, size_t vpsCount,
                                          const uint8_t *const *spsNals, const size_t *spsSizes, size_t spsCount,
                                          const uint8_t *const *ppsNals, const size_t *ppsSizes, size_t ppsCount) {
    VkResult res = garnet_vt_h265_parameters_init_many(&eng->h265, vpsNals, vpsSizes, vpsCount,
                                                       spsNals, spsSizes, spsCount, ppsNals, ppsSizes, ppsCount);
    if (res != VK_SUCCESS) return res;
    eng->nativeParamsReady = true;
    return setup_h265_decode_session_from_params(eng);
}

static bool find_annex_b_start(const uint8_t *data, size_t bytes, size_t from,
                               size_t *startPos, size_t *prefixLen) {
    for (size_t i = from; i + 2 < bytes; ++i) {
        if (data[i] == 0 && data[i + 1] == 0) {
            if (data[i + 2] == 1) {
                *startPos = i;
                *prefixLen = 3;
                return true;
            }
            if (i + 3 < bytes && data[i + 2] == 0 && data[i + 3] == 1) {
                *startPos = i;
                *prefixLen = 4;
                return true;
            }
        }
    }
    return false;
}

struct nal_scan_result {
    const uint8_t *vps[GARNET_VT_H265_MAX_VPS];
    size_t vpsSz[GARNET_VT_H265_MAX_VPS];
    size_t vpsCnt;
    const uint8_t *sps[GARNET_VT_H264_MAX_SPS];
    size_t spsSz[GARNET_VT_H264_MAX_SPS];
    size_t spsCnt;
    const uint8_t *pps[GARNET_VT_H264_MAX_PPS];
    size_t ppsSz[GARNET_VT_H264_MAX_PPS];
    size_t ppsCnt;
    const uint8_t *slices[GARNET_VT_ENGINE_MAX_SLICES];
    size_t sliceSz[GARNET_VT_ENGINE_MAX_SLICES];
    uint32_t sliceCnt;
    size_t packedBytes;
};

static VkResult scan_nals(uint32_t fourcc, const uint8_t *data, size_t bytes, uint8_t nalLengthSize,
                          struct nal_scan_result *out) {
    memset(out, 0, sizeof(*out));
    if (!data || !bytes || bytes > GARNET_VT_ENGINE_MAX_SAMPLE)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    size_t cursor = 0;
    while (cursor < bytes) {
        const uint8_t *nal = NULL;
        size_t nalLen = 0;
        if (nalLengthSize == 0) {
            size_t scPos = 0, scLen = 0;
            if (!find_annex_b_start(data, bytes, cursor, &scPos, &scLen)) break;
            const size_t body = scPos + scLen;
            size_t nextPos = 0, nextLen = 0;
            const size_t end = find_annex_b_start(data, bytes, body, &nextPos, &nextLen) ? nextPos : bytes;
            nal = data + body;
            nalLen = end - body;
            cursor = end;
        } else {
            if (nalLengthSize != 1 && nalLengthSize != 2 && nalLengthSize != 4)
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (bytes - cursor < nalLengthSize) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            uint32_t n = 0;
            for (uint8_t b = 0; b < nalLengthSize; ++b) n = (n << 8) | data[cursor++];
            if (n > bytes - cursor) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            nal = data + cursor;
            nalLen = n;
            cursor += n;
        }
        if (!nalLen) continue;
        if (fourcc == 'avc1') {
            const uint8_t t = nal[0] & 0x1fu;
            if (t == 7u) {
                if (out->spsCnt < GARNET_VT_H264_MAX_SPS) {
                    out->sps[out->spsCnt] = nal;
                    out->spsSz[out->spsCnt++] = nalLen;
                }
            } else if (t == 8u) {
                if (out->ppsCnt < GARNET_VT_H264_MAX_PPS) {
                    out->pps[out->ppsCnt] = nal;
                    out->ppsSz[out->ppsCnt++] = nalLen;
                }
            } else if (t >= 1u && t <= 5u) {
                if (out->sliceCnt >= GARNET_VT_ENGINE_MAX_SLICES) return VK_INCOMPLETE;
                out->slices[out->sliceCnt] = nal;
                out->sliceSz[out->sliceCnt++] = nalLen;
                out->packedBytes += 4u + nalLen;
            }
        } else {
            if (nalLen < 2u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            const uint8_t t = (nal[0] >> 1) & 0x3fu;
            if (t == 32u) {
                if (out->vpsCnt < GARNET_VT_H265_MAX_VPS) {
                    out->vps[out->vpsCnt] = nal;
                    out->vpsSz[out->vpsCnt++] = nalLen;
                }
            } else if (t == 33u) {
                if (out->spsCnt < GARNET_VT_H265_MAX_SPS) {
                    out->sps[out->spsCnt] = nal;
                    out->spsSz[out->spsCnt++] = nalLen;
                }
            } else if (t == 34u) {
                if (out->ppsCnt < GARNET_VT_H265_MAX_PPS) {
                    out->pps[out->ppsCnt] = nal;
                    out->ppsSz[out->ppsCnt++] = nalLen;
                }
            } else if (t < 32u) {
                if (out->sliceCnt >= GARNET_VT_ENGINE_MAX_SLICES) return VK_INCOMPLETE;
                out->slices[out->sliceCnt] = nal;
                out->sliceSz[out->sliceCnt++] = nalLen;
                out->packedBytes += 4u + nalLen;
            }
        }
    }
    return out->sliceCnt ? VK_SUCCESS : VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
}

VkResult garnet_vt_decode_engine_create(struct garnet_vt_device *device,
                                        const struct garnet_vt_decode_config *config,
                                        struct garnet_vt_decode_engine **outEngine) {
    if (!config || !outEngine) return VK_ERROR_INITIALIZATION_FAILED;
    *outEngine = NULL;
    const bool hasVk = device && device->handles.device && device->handles.videoQueue &&
                       device->handles.graphicsQueue && device->handles.submit;
    if (config->fourcc != 'avc1' && config->fourcc != 'hvc1')
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!config->width || !config->height || config->width > 8192u || config->height > 4352u)
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    if (config->fourcc == 'avc1' && config->bitDepth != 8u)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (config->fourcc == 'hvc1' && config->bitDepth != 8u && config->bitDepth != 10u)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;

    struct garnet_vt_decode_engine *eng = calloc(1, sizeof(*eng));
    if (!eng) return VK_ERROR_OUT_OF_HOST_MEMORY;
    eng->fourcc = config->fourcc;
    eng->bitDepth = config->bitDepth;
    eng->fullRange = config->fullRange;
    eng->coded = (VkExtent2D){ config->width, config->height };
    eng->pixelFormat = config->bitDepth == 10u ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16
                                               : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    eng->defaultBudgetNs = config->frameBudgetNs ? config->frameBudgetNs : GARNET_VT_DEFAULT_FRAME_DUR_NS;

    VkResult res = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (pthread_mutex_init(&eng->lock, NULL) != 0) goto fail;
    eng->lockInit = true;

    /* Default primary backend: Direct Native VCN 5.0 (unless GARNET_VCN_NATIVE=0 or unsupported). */
    const struct garnet_vcn5_profile_desc nativeProf = {
        .codec = garnet_vcn5_codec_from_fourcc(config->fourcc),
        .direction = GARNET_VCN5_DIR_DECODE,
        .width = config->width,
        .height = config->height,
        .bit_depth = config->bitDepth,
        .full_range = config->fullRange,
    };
    enum garnet_vcn5_fallback_reason fbReason = GARNET_VCN5_FALLBACK_NONE;
    if (!config->requireVulkan && garnet_vcn5_session_open(&nativeProf, NULL, &eng->nativeSession, &fbReason) == GARNET_VCN5_OK) {
        eng->nativeActive = true;
        eng->fallbackReason = GARNET_VCN5_FALLBACK_NONE;
    } else {
        eng->nativeActive = false;
        eng->fallbackReason = fbReason;
    }

    /* Parse out-of-band codec parameter sets up-front so native VCN 5.0 has real SPS/PPS/VPS even without Vulkan. */
    if (config->fourcc == 'avc1' && config->spsCount && config->ppsCount) {
        if (garnet_vt_h264_parameters_init_many(&eng->h264, config->spsNals, config->spsSizes, config->spsCount,
                                                config->ppsNals, config->ppsSizes, config->ppsCount) == VK_SUCCESS) {
            eng->nativeParamsReady = true;
        }
    } else if (config->fourcc == 'hvc1' && config->vpsCount && config->spsCount && config->ppsCount) {
        if (garnet_vt_h265_parameters_init_many(&eng->h265, config->vpsNals, config->vpsSizes, config->vpsCount,
                                                config->spsNals, config->spsSizes, config->spsCount,
                                                config->ppsNals, config->ppsSizes, config->ppsCount) == VK_SUCCESS) {
            eng->nativeParamsReady = true;
        }
    }

    if (hasVk) {
        eng->sharedOwner = garnet_vt_retain_shared_for_device(device);
        eng->handles = device->handles;
        if (!init_import_device_from_handles(&eng->handles, &config->surfaceOps, &eng->imports)) {
            res = VK_ERROR_INITIALIZATION_FAILED;
            goto fail;
        }
        eng->importLockInit = true;

        res = garnet_vt_ring_init(&eng->handles, false, NULL, &eng->ring);
        if (res != VK_SUCCESS) goto fail;
        garnet_vt_telemetry_init(&eng->ring.telemetry, eng->defaultBudgetNs);
        eng->hasVulkanFallback = true;

        if (config->fourcc == 'avc1' && config->spsCount && config->ppsCount) {
            res = setup_h264_decode_session(eng, config->spsNals, config->spsSizes, config->spsCount,
                                            config->ppsNals, config->ppsSizes, config->ppsCount);
            if (res != VK_SUCCESS) goto fail;
        } else if (config->fourcc == 'hvc1' && config->vpsCount && config->spsCount && config->ppsCount) {
            res = setup_h265_decode_session(eng, config->vpsNals, config->vpsSizes, config->vpsCount,
                                            config->spsNals, config->spsSizes, config->spsCount,
                                            config->ppsNals, config->ppsSizes, config->ppsCount);
            if (res != VK_SUCCESS) goto fail;
        }
    } else if (!eng->nativeActive) {
        res = VK_ERROR_INITIALIZATION_FAILED;
        goto fail;
    } else {
        eng->imports.retain = config->surfaceOps.retain;
        eng->imports.release = config->surfaceOps.release;
        eng->imports.lockSurface = config->surfaceOps.lockSurface;
        eng->imports.unlockSurface = config->surfaceOps.unlockSurface;
    }

    *outEngine = eng;
    return VK_SUCCESS;

fail:
    decode_engine_free_now(eng);
    return res;
}

VkResult garnet_vt_decode_engine_submit(struct garnet_vt_decode_engine *engine,
                                        const struct garnet_vt_decode_submit *req,
                                        uint64_t *outFence) {
    if (!engine || !req || !req->bitstream || !req->bitstreamBytes || !req->outputSurface || !outFence)
        return VK_ERROR_INITIALIZATION_FAILED;
    *outFence = 0;

    pthread_mutex_lock(&engine->lock);
    if (engine->nativeActive && engine->nativeSession) {
        /* Extract in-band SPS/PPS/VPS if out-of-band params were not supplied at create time. */
        if (!engine->nativeParamsReady) {
            struct nal_scan_result inband;
            if (scan_nals(engine->fourcc, req->bitstream, req->bitstreamBytes, req->nalLengthSize, &inband) == VK_SUCCESS) {
                if (engine->fourcc == 'avc1' && inband.spsCnt && inband.ppsCnt) {
                    if (garnet_vt_h264_parameters_init_many(&engine->h264, inband.sps, inband.spsSz, inband.spsCnt,
                                                            inband.pps, inband.ppsSz, inband.ppsCnt) == VK_SUCCESS)
                        engine->nativeParamsReady = true;
                } else if (engine->fourcc == 'hvc1' && inband.vpsCnt && inband.spsCnt && inband.ppsCnt) {
                    if (garnet_vt_h265_parameters_init_many(&engine->h265, inband.vps, inband.vpsSz, inband.vpsCnt,
                                                            inband.sps, inband.spsSz, inband.spsCnt,
                                                            inband.pps, inband.ppsSz, inband.ppsCnt) == VK_SUCCESS)
                        engine->nativeParamsReady = true;
                }
            }
        }

        enum garnet_vcn5_status nst = GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
        uint64_t nativeFence = 0ull;
        if (engine->nativeParamsReady) {
            const struct garnet_vt_layout *ly = &req->outputSurface->layout;
            struct garnet_vcn5_decode_job job;
            memset(&job, 0, sizeof(job));
            job.bitstream = req->bitstream;
            job.bitstream_bytes = req->bitstreamBytes;
            job.nal_length_size = req->nalLengthSize;
            job.slice_offsets = req->sliceOffsets;
            job.slice_count = req->sliceCount;
            job.width = ly->width ? ly->width : engine->coded.width;
            job.height = ly->height ? ly->height : engine->coded.height;
            job.output_y_pitch = ly->pitch[0];
            job.output_uv_pitch = ly->pitch[1];
            if (ly->offset[1] > ly->offset[0] && ly->offset[1] - ly->offset[0] <= UINT32_MAX) {
                job.output_chroma_offset = (uint32_t)(ly->offset[1] - ly->offset[0]);
            }
            /* Supply page-aligned host backing for zero-CPU BO_IMPORT_HOST / SDMA writeback;
             * copy_output_cb / output_buf remain wired as fail-closed CPU fallback only! */
            if (req->outputSurface->base != 0u && ly->bytes > ly->offset[0]) {
                job.zero_copy_host_base = (void *)(uintptr_t)req->outputSurface->base;
                job.zero_copy_host_bytes = (size_t)ly->bytes;
                job.zero_copy_plane0_offset = (size_t)ly->offset[0];
            }
            if (engine->fourcc == 'avc1') {
                job.h264_params = &engine->h264;
                job.h264_dpb = &engine->h264Dpb;
            } else {
                job.h265_params = &engine->h265;
                job.h265_dpb = &engine->h265Dpb;
            }
            job.timeout_ns = GARNET_VCN5_DEFAULT_TIMEOUT_NS;

            bool hasWriteback = false;
            if (engine->imports.lockSurface && req->outputSurface->owner) {
                struct native_surface_writeback *wb =
                    (struct native_surface_writeback *)calloc(1, sizeof(*wb));
                if (wb) {
                    wb->release = engine->imports.release;
                    wb->lockSurface = engine->imports.lockSurface;
                    wb->unlockSurface = engine->imports.unlockSurface;
                    wb->owner = req->outputSurface->owner;
                    wb->layout = *ly;
                    if (engine->imports.retain) engine->imports.retain(wb->owner);
                    job.copy_output_cb = native_writeback_surface_cb;
                    job.release_output_cb = native_release_surface_cb;
                    job.copy_output_ctx = wb;
                    hasWriteback = true;
                } else {
                    nst = GARNET_VCN5_ERR_NO_MEMORY;
                }
            } else if (req->outputSurface->base != 0u && ly->bytes > ly->offset[0]) {
                job.output_buf = (void *)(req->outputSurface->base + ly->offset[0]);
                job.output_buf_bytes = (size_t)(ly->bytes - ly->offset[0]);
                hasWriteback = true;
            }

            if (hasWriteback) {
                nst = garnet_vcn5_session_submit_decode(engine->nativeSession, &job, &nativeFence);
            }
        }
        if (nst == GARNET_VCN5_OK && nativeFence != 0ull) {
            engine->nativeDecodedAny = true;
            *outFence = nativeFence | GARNET_VT_NATIVE_FENCE_BIT;
            pthread_mutex_unlock(&engine->lock);
            return VK_SUCCESS;
        }
        if (nst == GARNET_VCN5_ERR_BUSY && engine->nativeDecodedAny) {
            /* Keep live native session & sibling in-flight fences intact on sustained backpressure. */
            pthread_mutex_unlock(&engine->lock);
            return VK_TIMEOUT;
        }
        /* Fail-closed automatic fallback: cleanly tear down native VCN 5.0 and fall through to Vulkan. */
        decode_engine_latch_fallback_locked(engine, fallback_reason_for_vcn5_status(nst, false));
        if (!engine->hasVulkanFallback) {
            pthread_mutex_unlock(&engine->lock);
            return nst == GARNET_VCN5_ERR_TIMEOUT ? VK_TIMEOUT : VK_ERROR_DEVICE_LOST;
        }
    }

    if (!engine->hasVulkanFallback || engine->poisoned || engine->ring.poisoned) {
        pthread_mutex_unlock(&engine->lock);
        return VK_ERROR_DEVICE_LOST;
    }

    if (!engine->sessionReady && engine->nativeParamsReady) {
        const VkResult initRes = (engine->fourcc == 'avc1')
                                     ? setup_h264_decode_session_from_params(engine)
                                     : setup_h265_decode_session_from_params(engine);
        if (initRes != VK_SUCCESS) {
            pthread_mutex_unlock(&engine->lock);
            return initRes;
        }
    }

    struct nal_scan_result scan;
    const bool preSplit = engine->sessionReady && req->sliceOffsets && req->sliceCount;
    VkResult res = VK_SUCCESS;
    if (!preSplit) {
        res = scan_nals(engine->fourcc, req->bitstream, req->bitstreamBytes, req->nalLengthSize, &scan);
        if (res != VK_SUCCESS) {
            pthread_mutex_unlock(&engine->lock);
            return res;
        }
        if (!engine->sessionReady) {
            if (engine->fourcc == 'avc1') {
                if (!scan.spsCnt || !scan.ppsCnt) {
                    pthread_mutex_unlock(&engine->lock);
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                }
                res = setup_h264_decode_session(engine, scan.sps, scan.spsSz, scan.spsCnt,
                                                scan.pps, scan.ppsSz, scan.ppsCnt);
            } else {
                if (!scan.vpsCnt || !scan.spsCnt || !scan.ppsCnt) {
                    pthread_mutex_unlock(&engine->lock);
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                }
                res = setup_h265_decode_session(engine, scan.vps, scan.vpsSz, scan.vpsCnt,
                                                scan.sps, scan.spsSz, scan.spsCnt,
                                                scan.pps, scan.ppsSz, scan.ppsCnt);
            }
            if (res != VK_SUCCESS) {
                pthread_mutex_unlock(&engine->lock);
                return res;
            }
        }
    }

    /* Serialize if a prior in-flight frame fell back to shared CPU staging. */
    if (garnet_vt_ring_has_inflight_staging(&engine->ring)) {
        res = garnet_vt_ring_drain(&engine->ring, &engine->imports, GARNET_VT_DEFAULT_TIMEOUT_NS,
                                   decode_slot_completed, engine);
        if (res != VK_SUCCESS) {
            pthread_mutex_unlock(&engine->lock);
            return res;
        }
    }

    struct garnet_vt_ring_slot *slot = NULL;
    res = garnet_vt_ring_acquire_slot(&engine->handles, &engine->ring, &engine->imports, true, true,
                                      GARNET_VT_DEFAULT_TIMEOUT_NS, decode_slot_completed, engine, &slot);
    if (res != VK_SUCCESS) {
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    const size_t payloadBytes = preSplit ? req->bitstreamBytes : scan.packedBytes;
    const size_t needBytes = payloadBytes + (size_t)engine->video.bitstreamSizeAlignment;
    res = garnet_vt_ring_ensure_bitstream(&engine->handles, &engine->video, &engine->profile.info,
                                          slot, needBytes, GARNET_VT_ENGINE_MAX_SAMPLE);
    if (res == VK_SUCCESS) {
        if (preSplit) {
            memcpy(slot->bitstream.mapping, req->bitstream, req->bitstreamBytes);
        } else {
            uint8_t *dst = slot->bitstream.mapping;
            size_t off = 0;
            for (uint32_t i = 0; i < scan.sliceCnt; ++i) {
                engine->sliceOffsets[i] = (uint32_t)off;
                dst[off++] = 0; dst[off++] = 0; dst[off++] = 0; dst[off++] = 1;
                memcpy(dst + off, scan.slices[i], scan.sliceSz[i]);
                off += scan.sliceSz[i];
            }
        }
    }
    if (res == VK_SUCCESS && !engine->dpbInitialized)
        res = garnet_vt_record_dpb(&engine->handles, &engine->dpb, slot->videoCmd);
    if (res == VK_SUCCESS)
        res = garnet_vt_ring_prepare_surface(&engine->handles, &engine->imports, slot, req->outputSurface,
                                             engine->coded, &engine->profile.info, true);

    struct garnet_vt_h264_dpb pending264 = {0};
    struct garnet_vt_h265_dpb pending265 = {0};
    int32_t targetSlot = -1;
    if (res == VK_SUCCESS) {
        const uint32_t *offs = preSplit ? req->sliceOffsets : engine->sliceOffsets;
        const uint32_t cnt = preSplit ? req->sliceCount : scan.sliceCnt;
        if (engine->fourcc == 'avc1') {
            res = garnet_vt_record_h264(&engine->handles, &engine->video, &engine->h264, slot->videoCmd,
                                        &slot->bitstream, payloadBytes, offs, cnt,
                                        &slot->picture.resource, engine->dpb.pictures,
                                        &engine->h264Dpb, &pending264);
            if (res == VK_SUCCESS && pending264.hasLastSetupSlot)
                targetSlot = (int32_t)pending264.lastSetupSlot;
        } else {
            res = garnet_vt_record_h265(&engine->handles, &engine->video, &engine->h265, slot->videoCmd,
                                        &slot->bitstream, payloadBytes, offs, cnt,
                                        &slot->picture.resource, engine->dpb.pictures,
                                        &engine->h265Dpb, &pending265);
            if (res == VK_SUCCESS && pending265.hasLastSetupSlot)
                targetSlot = (int32_t)pending265.lastSetupSlot;
        }
    }

    if (res != VK_SUCCESS) {
        garnet_vt_ring_abort_slot(&engine->ring, &engine->imports, slot);
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    const uint64_t budget = req->frameBudgetNs ? req->frameBudgetNs : engine->defaultBudgetNs;
    res = garnet_vt_ring_submit_slot_deferred(&engine->handles, &engine->ring, slot, true, true,
                                              budget, targetSlot, 0, NULL);
    if (res != VK_SUCCESS) {
        engine->poisoned = true;
        if (targetSlot >= 0) {
            if (engine->fourcc == 'avc1') garnet_vt_h264_dpb_clear_slot(&engine->h264Dpb, targetSlot);
            else garnet_vt_h265_dpb_clear_slot(&engine->h265Dpb, targetSlot);
        }
        if (slot->state == GARNET_VT_SLOT_RECORDING)
            garnet_vt_ring_abort_slot(&engine->ring, &engine->imports, slot);
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    engine->dpbInitialized = true;
    if (engine->fourcc == 'avc1') engine->h264Dpb = pending264;
    else engine->h265Dpb = pending265;
    *outFence = slot->fenceId;
    pthread_mutex_unlock(&engine->lock);
    return VK_SUCCESS;
}

VkResult garnet_vt_decode_engine_query_fence(struct garnet_vt_decode_engine *engine,
                                             uint64_t fence, bool wait, uint64_t timeoutNs,
                                             enum garnet_vt_fence_status *outStatus) {
    if (!engine || !outStatus) return VK_ERROR_INITIALIZATION_FAILED;
    *outStatus = GARNET_VT_FENCE_ERROR;
    if (!fence) {
        *outStatus = GARNET_VT_FENCE_COMPLETE;
        return VK_SUCCESS;
    }

    pthread_mutex_lock(&engine->lock);
    if ((fence & GARNET_VT_NATIVE_FENCE_BIT) != 0ull) {
        if (!engine->nativeActive || !engine->nativeSession) {
            *outStatus = GARNET_VT_FENCE_ERROR;
            pthread_mutex_unlock(&engine->lock);
            return VK_ERROR_DEVICE_LOST;
        }
        bool done = false;
        const enum garnet_vcn5_status nst = garnet_vcn5_session_query_fence(
            engine->nativeSession, fence & ~GARNET_VT_NATIVE_FENCE_BIT, wait, timeoutNs, &done, NULL);
        if (nst == GARNET_VCN5_OK) {
            *outStatus = done ? GARNET_VT_FENCE_COMPLETE : GARNET_VT_FENCE_PENDING;
            pthread_mutex_unlock(&engine->lock);
            return VK_SUCCESS;
        }
        decode_engine_latch_fallback_locked(engine, fallback_reason_for_vcn5_status(nst, true));
        *outStatus = GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return nst == GARNET_VCN5_ERR_TIMEOUT ? VK_TIMEOUT : VK_ERROR_DEVICE_LOST;
    }
    if (!engine->hasVulkanFallback) {
        *outStatus = GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return VK_ERROR_DEVICE_LOST;
    }
    VkResult res = garnet_vt_ring_poll_completed(&engine->ring, &engine->imports, decode_slot_completed, engine);
    if (res != VK_SUCCESS) {
        *outStatus = GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return res;
    }
    if (engine->failedFence && fence >= engine->failedFence) {
        *outStatus = GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return VK_ERROR_DEVICE_LOST;
    }
    if (fence <= engine->lastRetiredFence) {
        *outStatus = GARNET_VT_FENCE_COMPLETE;
        pthread_mutex_unlock(&engine->lock);
        return VK_SUCCESS;
    }
    if (!wait) {
        *outStatus = engine->ring.inFlight ? GARNET_VT_FENCE_PENDING : GARNET_VT_FENCE_COMPLETE;
        pthread_mutex_unlock(&engine->lock);
        return VK_SUCCESS;
    }

    const uint64_t waitNs = timeoutNs ? timeoutNs : GARNET_VT_DEFAULT_TIMEOUT_NS;
    while (engine->ring.inFlight > 0 && engine->lastRetiredFence < fence) {
        res = garnet_vt_ring_retire_oldest(&engine->ring, &engine->imports, waitNs,
                                           decode_slot_completed, engine);
        if (res != VK_SUCCESS) {
            *outStatus = GARNET_VT_FENCE_ERROR;
            pthread_mutex_unlock(&engine->lock);
            return res;
        }
    }
    *outStatus = engine->lastRetiredFence >= fence ? GARNET_VT_FENCE_COMPLETE : GARNET_VT_FENCE_ERROR;
    pthread_mutex_unlock(&engine->lock);
    return *outStatus == GARNET_VT_FENCE_COMPLETE ? VK_SUCCESS : VK_ERROR_DEVICE_LOST;
}

VkResult garnet_vt_decode_engine_flush(struct garnet_vt_decode_engine *engine, uint64_t timeoutNs) {
    if (!engine) return VK_ERROR_INITIALIZATION_FAILED;
    pthread_mutex_lock(&engine->lock);
    VkResult res = VK_SUCCESS;
    if (engine->nativeActive && engine->nativeSession) {
        const enum garnet_vcn5_status nst = garnet_vcn5_session_flush(
            engine->nativeSession, timeoutNs ? timeoutNs : GARNET_VCN5_DEFAULT_TIMEOUT_NS);
        if (nst != GARNET_VCN5_OK) {
            decode_engine_latch_fallback_locked(engine, fallback_reason_for_vcn5_status(nst, true));
            res = nst == GARNET_VCN5_ERR_TIMEOUT ? VK_TIMEOUT : VK_ERROR_DEVICE_LOST;
        }
    }
    if (res == VK_SUCCESS && engine->hasVulkanFallback) {
        res = garnet_vt_ring_drain(&engine->ring, &engine->imports,
                                   timeoutNs ? timeoutNs : GARNET_VT_DEFAULT_TIMEOUT_NS,
                                   decode_slot_completed, engine);
    }
    pthread_mutex_unlock(&engine->lock);
    return res;
}

void garnet_vt_decode_engine_destroy(struct garnet_vt_decode_engine *engine) {
    if (!engine) return;
    pthread_mutex_lock(&engine->lock);
    if (engine->nativeSession) {
        garnet_vcn5_session_close(engine->nativeSession);
        engine->nativeSession = NULL;
        engine->nativeActive = false;
    }
    const bool idle = !engine->hasVulkanFallback ||
                      garnet_vt_ring_try_retire_all(&engine->ring, &engine->imports,
                                                    decode_slot_completed, engine);
    pthread_mutex_unlock(&engine->lock);
    if (idle) {
        decode_engine_free_now(engine);
        return;
    }
    /* Offload wedged/timed-out Vulkan session to async retirement queue so destroy never deadlocks. */
    (void)garnet_vt_retire_queue_enqueue(garnet_vt_global_retire_queue(), engine,
                                         decode_engine_poll_wedged, decode_engine_free_now);
}

bool garnet_vt_decode_engine_is_native(const struct garnet_vt_decode_engine *engine) {
    if (!engine) return false;
    struct garnet_vt_decode_engine *e = (struct garnet_vt_decode_engine *)engine;
    pthread_mutex_lock(&e->lock);
    const bool active = e->nativeActive;
    pthread_mutex_unlock(&e->lock);
    return active;
}

enum garnet_vcn5_fallback_reason garnet_vt_decode_engine_fallback_reason(
    const struct garnet_vt_decode_engine *engine) {
    if (!engine) return GARNET_VCN5_FALLBACK_NONE;
    struct garnet_vt_decode_engine *e = (struct garnet_vt_decode_engine *)engine;
    pthread_mutex_lock(&e->lock);
    const enum garnet_vcn5_fallback_reason r = e->fallbackReason;
    pthread_mutex_unlock(&e->lock);
    return r;
}

/* ---------- Shared Encode Engine (H.264 / HEVC) ---------- */

struct encode_slot_record {
    uint64_t fence;
    uint8_t *outBitstream;
    size_t outCapacity;
    size_t encodedBytes;
    VkResult status;
    bool completed;
};

#define GARNET_VT_ENC_HISTORY 16u

struct garnet_vt_encode_engine {
    struct garnet_vt_shared_device *sharedOwner;
    struct garnet_video_device handles;
    struct garnet_vcn5_session *nativeSession;
    enum garnet_vcn5_fallback_reason fallbackReason;
    bool nativeActive;
    bool hasVulkanFallback;
    uint32_t fourcc;
    uint32_t bitDepth;
    VkFormat inputFormat;
    VkExtent2D extent;
    VkExtent2D codedExtent;
    int32_t qp;
    uint64_t frameBudgetNs;
    struct garnet_vt_profile profile;
    VkVideoEncodeProfileRgbConversionInfoVALVE rgbProfile;
    struct garnet_vt_rate_control rate;
    struct garnet_vt_session video;
    struct garnet_vt_dpb_image dpb;
    struct garnet_vt_h264_encoder h264Enc;
    struct garnet_vt_h265_encoder h265Enc;
    bool hasNativeEncParams;
    struct garnet_vt_h264_encode_state h264Ref;
    struct garnet_vt_h265_encode_state h265Ref;
    struct garnet_vt_import_device imports;
    struct garnet_vt_ring ring;
    struct encode_slot_record slotRecs[GARNET_VT_INFLIGHT_SLOTS];
    struct encode_slot_record history[GARNET_VT_ENC_HISTORY];
    uint32_t historyCursor;
    pthread_mutex_t lock;
    bool lockInit;
    bool importLockInit;
    bool dpbInitialized;
    bool poisoned;
    uint64_t lastRetiredFence;
};

static void encode_engine_latch_fallback_locked(struct garnet_vt_encode_engine *eng,
                                                enum garnet_vcn5_fallback_reason reason) {
    if (eng->nativeSession) {
        garnet_vcn5_session_close(eng->nativeSession);
        eng->nativeSession = NULL;
    }
    eng->nativeActive = false;
    if (eng->fallbackReason == GARNET_VCN5_FALLBACK_NONE) {
        eng->fallbackReason = reason;
    }
}

static void encode_slot_completed(void *ctx, struct garnet_vt_ring_slot *slot, VkResult retireResult) {
    struct garnet_vt_encode_engine *eng = ctx;
    struct encode_slot_record *rec = &eng->slotRecs[slot->index];
    rec->status = retireResult;
    rec->encodedBytes = 0;
    if (retireResult == VK_SUCCESS) {
        const VkVideoEncodeInfoKHR region = {
            .dstBuffer = slot->bitstream.buffer,
            .dstBufferRange = slot->bitstream.bytes,
        };
        const uint8_t *payload = NULL;
        size_t bytes = 0;
        const VkResult fb = garnet_vt_read_encode_feedback(&eng->handles, slot->feedback, &region,
                                                           &slot->bitstream, &payload, &bytes);
        if (fb != VK_SUCCESS) {
            rec->status = fb;
            eng->poisoned = true;
        } else {
            rec->encodedBytes = bytes;
            if (rec->outBitstream && rec->outCapacity) {
                const size_t copyBytes = bytes <= rec->outCapacity ? bytes : rec->outCapacity;
                memcpy(rec->outBitstream, payload, copyBytes);
            }
            if (slot->fenceId > eng->lastRetiredFence)
                eng->lastRetiredFence = slot->fenceId;
        }
    } else {
        eng->poisoned = true;
    }
    rec->completed = true;
    eng->history[eng->historyCursor % GARNET_VT_ENC_HISTORY] = *rec;
    ++eng->historyCursor;
}

static bool encode_engine_poll_wedged(void *session) {
    struct garnet_vt_encode_engine *eng = session;
    return garnet_vt_ring_try_retire_all(&eng->ring, &eng->imports, encode_slot_completed, eng);
}

static void encode_engine_free_now(void *session) {
    struct garnet_vt_encode_engine *eng = session;
    if (!eng) return;
    if (eng->nativeSession) {
        garnet_vcn5_session_close(eng->nativeSession);
        eng->nativeSession = NULL;
    }
    eng->nativeActive = false;
    const struct garnet_video_device *dev = &eng->handles;
    if (eng->hasVulkanFallback) {
        garnet_vt_ring_destroy(dev, &eng->ring);
        garnet_vt_destroy_dpb(dev, &eng->dpb);
        garnet_vt_destroy_session(dev, &eng->video);
    }
    if (eng->importLockInit) {
        garnet_vt_import_purge(&eng->imports);
        pthread_mutex_destroy(&eng->imports.lock);
    }
    if (eng->lockInit) pthread_mutex_destroy(&eng->lock);
    struct garnet_vt_shared_device *owner = eng->sharedOwner;
    free(eng);
    garnet_vt_release_shared_device(owner);
}

VkResult garnet_vt_encode_engine_create(struct garnet_vt_device *device,
                                        const struct garnet_vt_encode_config *config,
                                        struct garnet_vt_encode_engine **outEngine) {
    if (!config || !outEngine) return VK_ERROR_INITIALIZATION_FAILED;
    *outEngine = NULL;
    const bool hasVk = device && device->handles.device && device->handles.videoQueue &&
                       device->handles.graphicsQueue && device->handles.submit;
    if (config->fourcc != 'avc1' && config->fourcc != 'hvc1')
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    const bool hevc = config->fourcc == 'hvc1';
    const uint32_t depth = config->bitDepth ? config->bitDepth : 8u;
    if ((!hevc && depth != 8u) || (hevc && depth != 8u && depth != 10u))
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    const VkFormat nv12 = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    const VkFormat p010 = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    const VkFormat inputFmt = config->inputFormat != VK_FORMAT_UNDEFINED ? config->inputFormat
                                                                         : (depth == 10u ? p010 : nv12);
    const bool rgb = inputFmt != nv12 && inputFmt != p010;
    if (rgb && (!hasVk || !device->handles.encodeRgb)) return VK_ERROR_FORMAT_NOT_SUPPORTED;

    struct garnet_vt_encode_engine *eng = calloc(1, sizeof(*eng));
    if (!eng) return VK_ERROR_OUT_OF_HOST_MEMORY;
    eng->fourcc = config->fourcc;
    eng->bitDepth = depth;
    eng->inputFormat = inputFmt;
    eng->extent = (VkExtent2D){ config->width, config->height };
    eng->codedExtent = eng->extent;
    eng->qp = config->qp > 0 ? config->qp : 24;
    eng->frameBudgetNs = garnet_vt_frame_budget_from_fps_ns(config->fpsNumerator ? config->fpsNumerator : 30u,
                                                            config->fpsDenominator ? config->fpsDenominator : 1u);

    VkResult res = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (pthread_mutex_init(&eng->lock, NULL) != 0) goto fail;
    eng->lockInit = true;

    /* Default primary backend: Direct Native VCN 5.0 (unless GARNET_VCN_NATIVE=0 or unsupported). */
    const uint32_t nativeLevelIdc = hevc
        ? garnet_vt_h265_level_idc_for_extent(config->width, config->height)
        : garnet_vt_h264_level_idc_for_extent(config->width, config->height);
    const struct garnet_vcn5_profile_desc nativeProf = {
        .codec = garnet_vcn5_codec_from_fourcc(config->fourcc),
        .direction = GARNET_VCN5_DIR_ENCODE,
        .width = config->width,
        .height = config->height,
        .bit_depth = depth,
        .full_range = config->fullRange,
        .is_rgb_input = rgb,
        .has_b_frames = false,
        .profile_idc = hevc ? (depth == 10u ? 2u : 1u)
                            : (config->h264Profile ? (uint32_t)config->h264Profile : 100u),
        .level_idc = nativeLevelIdc,
        .cabac = !hevc && (config->h264Profile != STD_VIDEO_H264_PROFILE_IDC_BASELINE),
        .rc = {
            .mode = config->averageBitrate
                        ? (config->constantBitrate ? GARNET_VCN5_RC_CBR : GARNET_VCN5_RC_VBR)
                        : GARNET_VCN5_RC_CQP,
            .target_bitrate = config->averageBitrate,
            .peak_bitrate = config->maxBitrate ? config->maxBitrate : config->averageBitrate,
            .fps_num = config->fpsNumerator ? config->fpsNumerator : 30u,
            .fps_den = config->fpsDenominator ? config->fpsDenominator : 1u,
            .qp_i = config->qp > 0 ? config->qp : 24,
            .qp_p = config->qp > 0 ? config->qp : 24,
            .min_qp = 1,
            .max_qp = 51,
        },
    };
    enum garnet_vcn5_fallback_reason fbReason = GARNET_VCN5_FALLBACK_NONE;
    if (garnet_vcn5_session_open(&nativeProf, NULL, &eng->nativeSession, &fbReason) == GARNET_VCN5_OK) {
        eng->nativeActive = true;
        eng->fallbackReason = GARNET_VCN5_FALLBACK_NONE;
    } else {
        eng->nativeActive = false;
        eng->fallbackReason = fbReason;
    }

    /* Prepare real H.264/HEVC encoder SPS/PPS/VPS parameters up-front for native VCN 5.0 too. */
    {
        struct garnet_vt_encode_color encColor = config->color;
        encColor.fullRange = config->fullRange;
        const VkExtent2D nativeCoded = {
            (eng->extent.width + (hevc ? 63u : 15u)) & ~(hevc ? 63u : 15u),
            (eng->extent.height + 15u) & ~15u,
        };
        if (hevc) {
            const StdVideoH265LevelIdc h265StdLevel =
                nativeLevelIdc >= 180u ? STD_VIDEO_H265_LEVEL_IDC_6_0
                                       : (nativeLevelIdc >= 153u ? STD_VIDEO_H265_LEVEL_IDC_5_1
                                                                 : STD_VIDEO_H265_LEVEL_IDC_4_0);
            if (garnet_vt_h265_encode_parameters_gop(&eng->h265Enc, nativeCoded, eng->extent, depth,
                                                     h265StdLevel, 2u, 0u, 1u,
                                                     &encColor) == VK_SUCCESS)
                eng->hasNativeEncParams = true;
        } else {
            const StdVideoH264ProfileIdc avcP =
                config->h264Profile ? config->h264Profile : STD_VIDEO_H264_PROFILE_IDC_HIGH;
            const StdVideoH264LevelIdc h264StdLevel =
                nativeLevelIdc >= 60u ? STD_VIDEO_H264_LEVEL_IDC_6_0
                                      : (nativeLevelIdc >= 51u ? STD_VIDEO_H264_LEVEL_IDC_5_1
                                                               : STD_VIDEO_H264_LEVEL_IDC_4_1);
            if (garnet_vt_h264_encode_parameters_cropped(&eng->h264Enc, nativeCoded, eng->extent, avcP,
                                                         h264StdLevel,
                                                         avcP != STD_VIDEO_H264_PROFILE_IDC_BASELINE,
                                                         false, 1u, &encColor) == VK_SUCCESS)
                eng->hasNativeEncParams = true;
        }
    }

    if (!hasVk) {
        if (!eng->nativeActive) {
            res = VK_ERROR_INITIALIZATION_FAILED;
            goto fail;
        }
        eng->imports.retain = config->surfaceOps.retain;
        eng->imports.release = config->surfaceOps.release;
        eng->imports.lockSurface = config->surfaceOps.lockSurface;
        eng->imports.unlockSurface = config->surfaceOps.unlockSurface;
        *outEngine = eng;
        return VK_SUCCESS;
    }

    eng->sharedOwner = garnet_vt_retain_shared_for_device(device);
    eng->handles = device->handles;
    if (!init_import_device_from_handles(&eng->handles, &config->surfaceOps, &eng->imports)) {
        res = VK_ERROR_INITIALIZATION_FAILED;
        goto fail;
    }
    eng->importLockInit = true;
    eng->hasVulkanFallback = true;

    const StdVideoH264ProfileIdc avcProf = config->h264Profile ? config->h264Profile : STD_VIDEO_H264_PROFILE_IDC_HIGH;
    res = garnet_vt_init_profile(&eng->profile, config->fourcc, VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
                                 VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, depth, avcProf, false);
    if (res != VK_SUCCESS) goto fail;
    if (rgb) {
        eng->rgbProfile = (VkVideoEncodeProfileRgbConversionInfoVALVE){
            .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_PROFILE_RGB_CONVERSION_INFO_VALVE,
            .pNext = eng->profile.info.pNext,
            .performEncodeRgbConversion = VK_TRUE,
        };
        eng->profile.info.pNext = &eng->rgbProfile;
    }

    VkVideoEncodeH264CapabilitiesKHR avcCaps = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR };
    VkVideoEncodeH265CapabilitiesKHR h265Caps = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR };
    VkVideoEncodeCapabilitiesKHR encCaps = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR,
        .pNext = hevc ? (void *)&h265Caps : (void *)&avcCaps,
    };
    VkVideoEncodeRgbConversionCapabilitiesVALVE rgbCaps = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RGB_CONVERSION_CAPABILITIES_VALVE,
        .pNext = &encCaps,
    };
    VkVideoCapabilitiesKHR caps = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR,
        .pNext = rgb ? (void *)&rgbCaps : (void *)&encCaps,
    };
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR query = (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)
        eng->handles.getInstanceProcAddr(eng->handles.instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    res = query ? query(eng->handles.physicalDevice, &eng->profile.info, &caps) : VK_ERROR_FEATURE_NOT_PRESENT;
    if (res != VK_SUCCESS) goto fail;

    struct garnet_vt_encode_color color = config->color;
    color.fullRange = config->fullRange;
    VkVideoEncodeRgbModelConversionFlagBitsVALVE rgbModel = VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE;
    if (rgb && !garnet_vt_select_rgb_model(rgbCaps.rgbModels, &color.matrixCoefficients, &rgbModel)) {
        res = VK_ERROR_FORMAT_NOT_SUPPORTED;
        goto fail;
    }
    const VkVideoEncodeSessionRgbConversionCreateInfoVALVE conversion = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_RGB_CONVERSION_CREATE_INFO_VALVE,
        .rgbModel = rgbModel,
        .rgbRange = VK_VIDEO_ENCODE_RGB_RANGE_COMPRESSION_NARROW_RANGE_BIT_VALVE,
        .xChromaOffset = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE,
        .yChromaOffset = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE,
    };

    if (!garnet_vt_encode_coded_extent(config->fourcc, eng->extent, caps.minCodedExtent, caps.maxCodedExtent,
                                       &eng->codedExtent)) {
        res = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        goto fail;
    }

    const int32_t minQp = hevc ? h265Caps.minQp : avcCaps.minQp;
    const int32_t maxQp = hevc ? h265Caps.maxQp : avcCaps.maxQp;
    eng->qp = config->qp > 0 ? config->qp : 24;
    if (eng->qp < minQp) eng->qp = minQp;
    if (eng->qp > maxQp) eng->qp = maxQp;

    const struct garnet_vt_rate_request rateReq = {
        .averageBitrate = config->averageBitrate,
        .maximumBitrate = config->maxBitrate,
        .frameRate = { config->fpsNumerator ? config->fpsNumerator : 30u,
                       config->fpsDenominator ? config->fpsDenominator : 1u },
        .lowLatency = config->lowLatency,
        .constantBitrate = config->constantBitrate,
    };
    res = garnet_vt_init_rate_control(&eng->rate, &rateReq, &encCaps);
    if (res != VK_SUCCESS) goto fail;
    garnet_vt_rate_control_rebind(&eng->rate);

    struct garnet_vt_h264_encoder h264Params;
    struct garnet_vt_h265_encoder h265Params;
    const void *codecParams = NULL;
    if (hevc) {
        res = garnet_vt_h265_encode_parameters_gop(&h265Params, eng->codedExtent, eng->extent, depth,
                                                   h265Caps.maxLevelIdc, 2u, 0u, 1u, &color);
        codecParams = &h265Params.info;
    } else {
        res = garnet_vt_h264_encode_parameters_cropped(&h264Params, eng->codedExtent, eng->extent, avcProf,
                                                       avcCaps.maxLevelIdc, avcProf != STD_VIDEO_H264_PROFILE_IDC_BASELINE,
                                                       false, 1u, &color);
        codecParams = &h264Params.info;
    }
    if (res != VK_SUCCESS) goto fail;

    const VkFormat dpbFmt = depth == 10u ? p010 : nv12;
    const VkVideoSessionCreateInfoKHR sinfo = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .pNext = rgb ? &conversion : NULL,
        .queueFamilyIndex = eng->handles.videoFamily,
        .pVideoProfile = &eng->profile.info,
        .maxCodedExtent = eng->codedExtent,
        .pictureFormat = inputFmt,
        .referencePictureFormat = dpbFmt,
        .maxDpbSlots = 2u,
        .maxActiveReferencePictures = 1u,
    };
    res = garnet_vt_create_session(&eng->handles, &sinfo, codecParams, &eng->video);
    if (res == VK_SUCCESS)
        res = garnet_vt_create_dpb(&eng->handles, &eng->profile.info, eng->codedExtent, dpbFmt, 2u, true, &eng->dpb);
    if (res == VK_SUCCESS)
        res = garnet_vt_ring_init(&eng->handles, true, &eng->profile.info, &eng->ring);
    if (res != VK_SUCCESS) goto fail;

    garnet_vt_telemetry_init(&eng->ring.telemetry, eng->frameBudgetNs);
    for (uint32_t i = 0; i < GARNET_VT_INFLIGHT_SLOTS; ++i) {
        res = garnet_vt_create_bitstream(&eng->handles, &eng->video, &eng->profile.info,
                                         GARNET_VT_ENGINE_ENC_BS_MIN, &eng->ring.slots[i].bitstream);
        if (res != VK_SUCCESS) goto fail;
    }

    *outEngine = eng;
    return VK_SUCCESS;

fail:
    encode_engine_free_now(eng);
    return res;
}

VkResult garnet_vt_encode_engine_submit(struct garnet_vt_encode_engine *engine,
                                        const struct garnet_vt_encode_submit *req,
                                        uint64_t *outFence) {
    if (!engine || !req || !req->inputSurface || !outFence) return VK_ERROR_INITIALIZATION_FAILED;
    *outFence = 0;

    pthread_mutex_lock(&engine->lock);
    if (engine->nativeActive && engine->nativeSession) {
        const struct garnet_vt_layout *ly = &req->inputSurface->layout;
        const uint32_t sampleBytes = (engine->bitDepth == 10u) ? 2u : 1u;
        const uint8_t *basePtr = NULL;
        bool lockedSurf = false;
        if (engine->imports.lockSurface && req->inputSurface->owner) {
            basePtr = (const uint8_t *)engine->imports.lockSurface(req->inputSurface->owner, true);
            lockedSurf = (basePtr != NULL);
        } else if (req->inputSurface->base != 0u) {
            basePtr = (const uint8_t *)req->inputSurface->base;
        }

        enum garnet_vcn5_status nst = GARNET_VCN5_ERR_INVALID_ARG;
        uint64_t nativeFence = 0ull;
        if (basePtr && ly->bytes > ly->offset[1] && ly->offset[1] > ly->offset[0]) {
            struct garnet_vcn5_encode_job job;
            memset(&job, 0, sizeof(job));
            job.input_luma = basePtr + ly->offset[0];
            job.input_luma_bytes = (size_t)(ly->offset[1] - ly->offset[0]);
            job.input_chroma = basePtr + ly->offset[1];
            job.input_chroma_bytes = (size_t)(ly->bytes - ly->offset[1]);
            job.luma_pitch = (ly->pitch[0] >= engine->extent.width * sampleBytes)
                                 ? (ly->pitch[0] / sampleBytes)
                                 : 0u;
            job.chroma_pitch = (ly->pitch[1] >= engine->extent.width * sampleBytes)
                                   ? (ly->pitch[1] / (2u * sampleBytes))
                                   : 0u;
            job.force_keyframe = req->forceKeyframe;
            job.qp = engine->qp;
            job.out_bitstream = req->outBitstream;
            job.out_bitstream_capacity = req->outBitstreamCapacity;
            job.timeout_ns = GARNET_VCN5_DEFAULT_TIMEOUT_NS;
            job.prepend_param_sets = true;
            if (engine->hasNativeEncParams) {
                if (engine->fourcc == 'hvc1') job.h265_enc = &engine->h265Enc;
                else job.h264_enc = &engine->h264Enc;
            }
            nst = garnet_vcn5_session_submit_encode(engine->nativeSession, &job, &nativeFence);
        }
        if (lockedSurf && engine->imports.unlockSurface) {
            engine->imports.unlockSurface(req->inputSurface->owner, true);
        }
        if (nst == GARNET_VCN5_OK && nativeFence != 0ull) {
            *outFence = nativeFence | GARNET_VT_NATIVE_FENCE_BIT;
            pthread_mutex_unlock(&engine->lock);
            return VK_SUCCESS;
        }
        if (nst == GARNET_VCN5_ERR_BUSY) {
            pthread_mutex_unlock(&engine->lock);
            return VK_TIMEOUT;
        }
        /* Fail-closed automatic fallback: cleanly tear down native VCN 5.0 and fall through to Vulkan. */
        encode_engine_latch_fallback_locked(engine, fallback_reason_for_vcn5_status(nst, false));
        if (!engine->hasVulkanFallback) {
            pthread_mutex_unlock(&engine->lock);
            return nst == GARNET_VCN5_ERR_TIMEOUT ? VK_TIMEOUT : VK_ERROR_DEVICE_LOST;
        }
    }

    if (!engine->hasVulkanFallback || engine->poisoned || engine->ring.poisoned) {
        pthread_mutex_unlock(&engine->lock);
        return VK_ERROR_DEVICE_LOST;
    }
    if (garnet_vt_ring_has_inflight_staging(&engine->ring)) {
        const VkResult dr = garnet_vt_ring_drain(&engine->ring, &engine->imports, GARNET_VT_DEFAULT_TIMEOUT_NS,
                                                 encode_slot_completed, engine);
        if (dr != VK_SUCCESS) {
            pthread_mutex_unlock(&engine->lock);
            return dr;
        }
    }

    struct garnet_vt_ring_slot *slot = NULL;
    VkResult res = garnet_vt_ring_acquire_slot(&engine->handles, &engine->ring, &engine->imports, true, true,
                                               GARNET_VT_DEFAULT_TIMEOUT_NS, encode_slot_completed, engine, &slot);
    if (res != VK_SUCCESS) {
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    if (!engine->dpbInitialized)
        res = garnet_vt_record_dpb(&engine->handles, &engine->dpb, slot->videoCmd);
    if (res == VK_SUCCESS)
        res = garnet_vt_ring_prepare_surface(&engine->handles, &engine->imports, slot, req->inputSurface,
                                             engine->codedExtent, &engine->profile.info, false);

    struct garnet_vt_h264_encode_state h264Pending = {0};
    struct garnet_vt_h265_encode_state h265Pending = {0};
    if (res == VK_SUCCESS) {
        PFN_vkResetQueryPool reset = (PFN_vkResetQueryPool)
            engine->handles.getDeviceProcAddr(engine->handles.device, "vkResetQueryPool");
        if (reset && slot->feedback) reset(engine->handles.device, slot->feedback, 0, 1);
        if (engine->fourcc == 'hvc1') {
            res = garnet_vt_record_h265_encode(&engine->handles, &engine->video, slot->videoCmd, &slot->bitstream,
                                               &slot->picture.resource, engine->dpb.pictures, &engine->h265Ref,
                                               req->forceKeyframe || !engine->h265Ref.valid,
                                               engine->qp, &engine->rate, slot->feedback, &h265Pending);
        } else {
            res = garnet_vt_record_h264_encode(&engine->handles, &engine->video, slot->videoCmd, &slot->bitstream,
                                               &slot->picture.resource, engine->dpb.pictures, &engine->h264Ref,
                                               req->forceKeyframe || !engine->h264Ref.valid,
                                               engine->qp, &engine->rate, slot->feedback, &h264Pending);
        }
    }

    if (res != VK_SUCCESS) {
        garnet_vt_ring_abort_slot(&engine->ring, &engine->imports, slot);
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    struct encode_slot_record *rec = &engine->slotRecs[slot->index];
    *rec = (struct encode_slot_record){
        .outBitstream = req->outBitstream,
        .outCapacity = req->outBitstreamCapacity,
    };

    res = garnet_vt_ring_submit_slot(&engine->handles, &engine->ring, slot, true, true,
                                     engine->frameBudgetNs, -1, 0, rec);
    if (res != VK_SUCCESS) {
        engine->poisoned = true;
        if (slot->state == GARNET_VT_SLOT_RECORDING)
            garnet_vt_ring_abort_slot(&engine->ring, &engine->imports, slot);
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    rec->fence = slot->fenceId;
    engine->dpbInitialized = true;
    if (engine->fourcc == 'hvc1') engine->h265Ref = h265Pending;
    else engine->h264Ref = h264Pending;
    *outFence = slot->fenceId;
    pthread_mutex_unlock(&engine->lock);
    return VK_SUCCESS;
}

static bool find_encode_history(const struct garnet_vt_encode_engine *eng, uint64_t fence,
                                struct encode_slot_record *out) {
    for (uint32_t i = 0; i < GARNET_VT_ENC_HISTORY; ++i) {
        if (eng->history[i].completed && eng->history[i].fence == fence) {
            *out = eng->history[i];
            return true;
        }
    }
    return false;
}

VkResult garnet_vt_encode_engine_query_fence(struct garnet_vt_encode_engine *engine,
                                             uint64_t fence, bool wait, uint64_t timeoutNs,
                                             enum garnet_vt_fence_status *outStatus,
                                             size_t *outEncodedBytes) {
    if (!engine || !outStatus) return VK_ERROR_INITIALIZATION_FAILED;
    *outStatus = GARNET_VT_FENCE_ERROR;
    if (outEncodedBytes) *outEncodedBytes = 0;
    if (!fence) {
        *outStatus = GARNET_VT_FENCE_COMPLETE;
        return VK_SUCCESS;
    }

    pthread_mutex_lock(&engine->lock);
    if ((fence & GARNET_VT_NATIVE_FENCE_BIT) != 0ull) {
        if (!engine->nativeActive || !engine->nativeSession) {
            *outStatus = GARNET_VT_FENCE_ERROR;
            pthread_mutex_unlock(&engine->lock);
            return VK_ERROR_DEVICE_LOST;
        }
        bool done = false;
        size_t encBytes = 0u;
        const enum garnet_vcn5_status nst = garnet_vcn5_session_query_fence(
            engine->nativeSession, fence & ~GARNET_VT_NATIVE_FENCE_BIT, wait, timeoutNs, &done, &encBytes);
        if (nst == GARNET_VCN5_OK) {
            if (outEncodedBytes) *outEncodedBytes = encBytes;
            *outStatus = done ? GARNET_VT_FENCE_COMPLETE : GARNET_VT_FENCE_PENDING;
            pthread_mutex_unlock(&engine->lock);
            return VK_SUCCESS;
        }
        encode_engine_latch_fallback_locked(engine, fallback_reason_for_vcn5_status(nst, true));
        *outStatus = GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return nst == GARNET_VCN5_ERR_TIMEOUT ? VK_TIMEOUT : VK_ERROR_DEVICE_LOST;
    }
    if (!engine->hasVulkanFallback) {
        *outStatus = GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return VK_ERROR_DEVICE_LOST;
    }
    VkResult res = garnet_vt_ring_poll_completed(&engine->ring, &engine->imports, encode_slot_completed, engine);
    if (res != VK_SUCCESS) {
        *outStatus = GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return res;
    }

    struct encode_slot_record rec = {0};
    if (find_encode_history(engine, fence, &rec)) {
        if (outEncodedBytes) *outEncodedBytes = rec.encodedBytes;
        *outStatus = rec.status == VK_SUCCESS ? GARNET_VT_FENCE_COMPLETE : GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return rec.status;
    }
    if (!wait) {
        *outStatus = engine->ring.inFlight ? GARNET_VT_FENCE_PENDING : GARNET_VT_FENCE_COMPLETE;
        pthread_mutex_unlock(&engine->lock);
        return VK_SUCCESS;
    }

    const uint64_t waitNs = timeoutNs ? timeoutNs : GARNET_VT_DEFAULT_TIMEOUT_NS;
    while (engine->ring.inFlight > 0 && !find_encode_history(engine, fence, &rec)) {
        res = garnet_vt_ring_retire_oldest(&engine->ring, &engine->imports, waitNs,
                                           encode_slot_completed, engine);
        if (res != VK_SUCCESS) {
            *outStatus = GARNET_VT_FENCE_ERROR;
            pthread_mutex_unlock(&engine->lock);
            return res;
        }
    }
    if (find_encode_history(engine, fence, &rec)) {
        if (outEncodedBytes) *outEncodedBytes = rec.encodedBytes;
        *outStatus = rec.status == VK_SUCCESS ? GARNET_VT_FENCE_COMPLETE : GARNET_VT_FENCE_ERROR;
        pthread_mutex_unlock(&engine->lock);
        return rec.status;
    }
    *outStatus = GARNET_VT_FENCE_COMPLETE;
    pthread_mutex_unlock(&engine->lock);
    return VK_SUCCESS;
}

VkResult garnet_vt_encode_engine_flush(struct garnet_vt_encode_engine *engine, uint64_t timeoutNs) {
    if (!engine) return VK_ERROR_INITIALIZATION_FAILED;
    pthread_mutex_lock(&engine->lock);
    VkResult res = VK_SUCCESS;
    if (engine->nativeActive && engine->nativeSession) {
        const enum garnet_vcn5_status nst = garnet_vcn5_session_flush(
            engine->nativeSession, timeoutNs ? timeoutNs : GARNET_VCN5_DEFAULT_TIMEOUT_NS);
        if (nst != GARNET_VCN5_OK) {
            encode_engine_latch_fallback_locked(engine, fallback_reason_for_vcn5_status(nst, true));
            res = nst == GARNET_VCN5_ERR_TIMEOUT ? VK_TIMEOUT : VK_ERROR_DEVICE_LOST;
        }
    }
    if (res == VK_SUCCESS && engine->hasVulkanFallback) {
        res = garnet_vt_ring_drain(&engine->ring, &engine->imports,
                                   timeoutNs ? timeoutNs : GARNET_VT_DEFAULT_TIMEOUT_NS,
                                   encode_slot_completed, engine);
    }
    pthread_mutex_unlock(&engine->lock);
    return res;
}

void garnet_vt_encode_engine_destroy(struct garnet_vt_encode_engine *engine) {
    if (!engine) return;
    pthread_mutex_lock(&engine->lock);
    if (engine->nativeSession) {
        garnet_vcn5_session_close(engine->nativeSession);
        engine->nativeSession = NULL;
        engine->nativeActive = false;
    }
    const bool idle = !engine->hasVulkanFallback ||
                      garnet_vt_ring_try_retire_all(&engine->ring, &engine->imports,
                                                    encode_slot_completed, engine);
    pthread_mutex_unlock(&engine->lock);
    if (idle) {
        encode_engine_free_now(engine);
        return;
    }
    (void)garnet_vt_retire_queue_enqueue(garnet_vt_global_retire_queue(), engine,
                                         encode_engine_poll_wedged, encode_engine_free_now);
}

bool garnet_vt_encode_engine_is_native(const struct garnet_vt_encode_engine *engine) {
    if (!engine) return false;
    struct garnet_vt_encode_engine *e = (struct garnet_vt_encode_engine *)engine;
    pthread_mutex_lock(&e->lock);
    const bool active = e->nativeActive;
    pthread_mutex_unlock(&e->lock);
    return active;
}

enum garnet_vcn5_fallback_reason garnet_vt_encode_engine_fallback_reason(
    const struct garnet_vt_encode_engine *engine) {
    if (!engine) return GARNET_VCN5_FALLBACK_NONE;
    struct garnet_vt_encode_engine *e = (struct garnet_vt_encode_engine *)engine;
    pthread_mutex_lock(&e->lock);
    const enum garnet_vcn5_fallback_reason r = e->fallbackReason;
    pthread_mutex_unlock(&e->lock);
    return r;
}
