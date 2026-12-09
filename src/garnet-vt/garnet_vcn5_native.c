/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Direct Native VCN 5.0 userspace client, unified-ring RB_CMD / DEC_MSG / ENC_MSG
 * IB builder, multi-concurrent per-job fence scheduler (16 per-owner matching
 * GARNET_VCN_QUEUE_MAX_PER_OWNER), coalescing VA allocator, timeout BO quarantine,
 * and strict fail-closed automatic fallback policy to RADV Vulkan Video.
 */
#include "garnet_vcn5_native.h"
#include "garnet_vcn5_abi.h"
#include "garnet_vt_h264.h"
#include "garnet_vt_h265.h"
#include "garnet_vt_av1_decode.h"
#include "garnet_vt_surface_layout.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#endif

#define GARNET_VCN5_SERVICE_NAME        "GarnetAccelerator"
#define GARNET_VCN5_MAX_TRACKED_BOS     512u
#define GARNET_VCN5_MAX_VA_FREE         256u
#define GARNET_VCN5_RETIRED_CACHE_LEN   64u
#define GARNET_VCN5_PAGE_ALIGN          4096ull
#define GARNET_VCN5_DESC_ALIGN          256ull
#define GARNET_VCN5_SLOT_IB_BYTES       8192u
#define GARNET_VCN5_SLOT_MSG_BYTES      8192u
#define GARNET_VCN5_SLOT_TABLE_BYTES    24576u
#define GARNET_VCN5_SLOT_FEEDBACK_BYTES 4096u
#define GARNET_VCN5_MAX_BITSTREAM_BYTES (32u << 20)
#define GARNET_VCN5_ENC_BS_MIN_BYTES    (1u << 20)
#define GARNET_VCN5_MAX_SLICES          256u
#define GARNET_VCN5_IORETURN_BUSY       ((int32_t)0xe00002d5u)
#define GARNET_VCN5_SDMA_COPY_MAX_BYTES 0x00400000u /* SDMA v7.0 COPY_LINEAR max chunk */
#define GARNET_VCN5_SDMA_COPY_PKT_DW    8u          /* SDMA v7.0 COPY_LINEAR packet dwords */
#define GARNET_VCN5_SDMA_OP_COPY        1u
#define GARNET_VCN5_SDMA_SUBOP_LINEAR   0u
#define GARNET_VCN5_SDMA_HDR_CPV        (1u << 19)

/* ---- Pure Environment, Codec & Profile Policy Helpers ---- */

static bool ascii_ieq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static bool is_busy_rc(int32_t rc) {
    return rc == GARNET_VCN5_IORETURN_BUSY || rc == -EBUSY;
}

bool garnet_vcn5_native_env_enabled(const char *env_val) {
    if (!env_val || env_val[0] == '\0') return true; /* Default ON */
    if (strcmp(env_val, "0") == 0 || ascii_ieq(env_val, "false") ||
        ascii_ieq(env_val, "off") || ascii_ieq(env_val, "no")) {
        return false;
    }
    return true;
}

bool garnet_vcn5_native_enabled(void) {
    return garnet_vcn5_native_env_enabled(getenv("GARNET_VCN_NATIVE"));
}

bool garnet_vcn5_zero_copy_env_enabled(const char *env_val) {
    if (!env_val || env_val[0] == '\0') return true; /* Default ON */
    if (strcmp(env_val, "0") == 0 || ascii_ieq(env_val, "false") ||
        ascii_ieq(env_val, "off") || ascii_ieq(env_val, "no")) {
        return false;
    }
    return true;
}

bool garnet_vcn5_zero_copy_enabled(void) {
    return garnet_vcn5_zero_copy_env_enabled(getenv("GARNET_VCN_ZERO_COPY"));
}

static bool env_opt_in_enabled(const char *env_val) {
    if (!env_val || env_val[0] == '\0') return false; /* Default OFF */
    return strcmp(env_val, "1") == 0 || ascii_ieq(env_val, "true") ||
           ascii_ieq(env_val, "on") || ascii_ieq(env_val, "yes");
}

bool garnet_vcn5_native_decode_opt_in_enabled(void) {
    return env_opt_in_enabled(getenv("GARNET_VCN_NATIVE_DECODE_TEST"));
}

static bool vcn5_av1_tier3_env_enabled(void) {
    return env_opt_in_enabled(getenv("GARNET_VCN_AV1_TIER3"));
}

enum garnet_vcn5_codec garnet_vcn5_codec_from_fourcc(uint32_t fourcc) {
    switch (fourcc) {
    case GARNET_VCN5_FOURCC_AVC1: return GARNET_VCN5_CODEC_H264;
    case GARNET_VCN5_FOURCC_HVC1: return GARNET_VCN5_CODEC_HEVC;
    case GARNET_VCN5_FOURCC_AV01: return GARNET_VCN5_CODEC_AV1;
    case GARNET_VCN5_FOURCC_VP09: return GARNET_VCN5_CODEC_VP9;
    default: return GARNET_VCN5_CODEC_NONE;
    }
}

const char *garnet_vcn5_fallback_reason_str(enum garnet_vcn5_fallback_reason reason) {
    switch (reason) {
    case GARNET_VCN5_FALLBACK_NONE:                return "none";
    case GARNET_VCN5_FALLBACK_ENV_DISABLED:        return "GARNET_VCN_NATIVE=0";
    case GARNET_VCN5_FALLBACK_OPEN_FAILED:         return "GRNT session open failed";
    case GARNET_VCN5_FALLBACK_ABI_MISMATCH:        return "GRNT ABI v2.0 mismatch";
    case GARNET_VCN5_FALLBACK_NO_CAP_MULTI_SUBMIT: return "missing VCN5 multi-submit capability";
    case GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE: return "unsupported codec profile for native VCN5";
    case GARNET_VCN5_FALLBACK_SESSION_INIT_ERROR:  return "native VCN5 session init error";
    case GARNET_VCN5_FALLBACK_SUBMIT_ERROR:        return "native VCN5 submit error";
    case GARNET_VCN5_FALLBACK_WAIT_ERROR:          return "native VCN5 wait error";
    case GARNET_VCN5_FALLBACK_TIMEOUT:             return "native VCN5 job timeout";
    default:                                       return "unknown";
    }
}

static uint32_t codec_disable_bit(enum garnet_vcn5_codec codec) {
    switch (codec) {
    case GARNET_VCN5_CODEC_H264: return RDNA4N_VIDEO_DISABLE_AVC;
    case GARNET_VCN5_CODEC_HEVC: return RDNA4N_VIDEO_DISABLE_HEVC;
    case GARNET_VCN5_CODEC_AV1:  return RDNA4N_VIDEO_DISABLE_AV1;
    case GARNET_VCN5_CODEC_VP9:  return RDNA4N_VIDEO_DISABLE_VP9;
    default: return 0u;
    }
}

bool garnet_vcn5_profile_supported(const struct garnet_vcn5_profile_desc *desc,
                                   uint32_t vcn_flags,
                                   uint32_t codec_disable_mask,
                                   enum garnet_vcn5_fallback_reason *reason_out) {
    if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_NONE;
    if (!desc || desc->width == 0u || desc->height == 0u) {
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE;
        return false;
    }
    if ((vcn_flags & RDNA4N_VIDEO_MULTI_SUBMIT) == 0u) {
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_NO_CAP_MULTI_SUBMIT;
        return false;
    }
    const uint32_t dir_bit = (desc->direction == GARNET_VCN5_DIR_ENCODE)
                                 ? RDNA4N_VIDEO_ENCODE
                                 : RDNA4N_VIDEO_DECODE;
    if ((vcn_flags & dir_bit) == 0u) {
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE;
        return false;
    }
    const uint32_t dis_bit = codec_disable_bit(desc->codec);
    if (dis_bit == 0u || (codec_disable_mask & dis_bit) != 0u) {
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE;
        return false;
    }

    if (desc->direction == GARNET_VCN5_DIR_DECODE) {
        switch (desc->codec) {
        case GARNET_VCN5_CODEC_H264:
            if (desc->bit_depth != 8u || desc->width > 4096u || desc->height > 4096u) {
                if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE;
                return false;
            }
            return true;
        case GARNET_VCN5_CODEC_HEVC:
            if ((desc->bit_depth != 8u && desc->bit_depth != 10u) ||
                desc->width > 8192u || desc->height > 4352u) {
                if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE;
                return false;
            }
            return true;
        case GARNET_VCN5_CODEC_AV1:
            if ((desc->bit_depth != 8u && desc->bit_depth != 10u) ||
                desc->film_grain || desc->width > 8192u || desc->height > 4352u) {
                if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE;
                return false;
            }
            return true;
        default:
            if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE;
            return false;
        }
    }

    /* Encode: H.264 (8-bit) and HEVC (8/10-bit), non-RGB, non-B-frame. */
    if (desc->is_rgb_input || desc->has_b_frames) {
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE;
        return false;
    }
    switch (desc->codec) {
    case GARNET_VCN5_CODEC_H264:
        if (desc->bit_depth != 8u || desc->width > 4096u || desc->height > 4096u) {
            if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE;
            return false;
        }
        return true;
    case GARNET_VCN5_CODEC_HEVC:
        if ((desc->bit_depth != 8u && desc->bit_depth != 10u) ||
            desc->width > 8192u || desc->height > 4352u) {
            if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE;
            return false;
        }
        return true;
    default:
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE;
        return false;
    }
}

/* ---- Platform Default Transport (macOS IOKit 'GRNT' ABI v2.0 / Non-macOS Fail-Closed) ---- */

static pthread_mutex_t g_transport_lock = PTHREAD_MUTEX_INITIALIZER;
static struct garnet_vcn5_transport g_override_transport;
static bool g_has_override_transport = false;

void garnet_vcn5_set_transport(const struct garnet_vcn5_transport *transport) {
    pthread_mutex_lock(&g_transport_lock);
    if (transport) {
        g_override_transport = *transport;
        g_has_override_transport = true;
    } else {
        memset(&g_override_transport, 0, sizeof(g_override_transport));
        g_has_override_transport = false;
    }
    pthread_mutex_unlock(&g_transport_lock);
}

#ifdef __APPLE__
static int32_t apple_open_session(void *user_ctx, const char *service_name, uint64_t *out_conn) {
    (void)user_ctx;
    if (!service_name || !out_conn) return -1;
    *out_conn = 0ull;
    io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(service_name));
    if (!svc) return -1;
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = KERN_FAILURE;
    for (int tries = 0; tries < 50; ++tries) {
        kr = IOServiceOpen(svc, mach_task_self(), GARNETN_UC_TYPE, &conn);
        if (kr != (kern_return_t)0xe00002c5u) break; /* kIOReturnExclusiveAccess */
        usleep(10000);
    }
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) return (int32_t)kr;
    *out_conn = (uint64_t)conn;
    return 0;
}

static void apple_close_session(void *user_ctx, uint64_t conn) {
    (void)user_ctx;
    if (conn != 0ull) (void)IOServiceClose((io_connect_t)conn);
}

static int32_t apple_hello(void *user_ctx, uint64_t conn, uint64_t client_abi, uint64_t client_flags,
                           uint64_t out4[4]) {
    (void)user_ctx;
    uint64_t in[2] = { client_abi, client_flags };
    uint32_t out_cnt = 4u;
    const kern_return_t kr = IOConnectCallScalarMethod((io_connect_t)conn, RDNA4N_SEL_HELLO,
                                                       in, 2u, out4, &out_cnt);
    return (kr == KERN_SUCCESS && out_cnt == 4u) ? 0 : (kr != KERN_SUCCESS ? (int32_t)kr : -1);
}

static int32_t apple_query_info(void *user_ctx, uint64_t conn, struct rdna4n_info *out_info) {
    (void)user_ctx;
    size_t out_sz = sizeof(*out_info);
    memset(out_info, 0, sizeof(*out_info));
    const kern_return_t kr = IOConnectCallStructMethod((io_connect_t)conn, RDNA4N_SEL_QUERYINFO,
                                                       NULL, 0u, out_info, &out_sz);
    return (kr == KERN_SUCCESS && out_sz == sizeof(*out_info)) ? 0 : (kr != KERN_SUCCESS ? (int32_t)kr : -1);
}

static int32_t apple_query_video(void *user_ctx, uint64_t conn, struct rdna4n_video_info *out_video) {
    (void)user_ctx;
    size_t out_sz = sizeof(*out_video);
    memset(out_video, 0, sizeof(*out_video));
    const kern_return_t kr = IOConnectCallStructMethod((io_connect_t)conn, RDNA4N_SEL_QUERY_VIDEO,
                                                       NULL, 0u, out_video, &out_sz);
    return (kr == KERN_SUCCESS && out_sz == sizeof(*out_video)) ? 0 : (kr != KERN_SUCCESS ? (int32_t)kr : -1);
}

static int32_t apple_bo_create(void *user_ctx, uint64_t conn, const struct rdna4n_gem_create_in *in,
                               uint64_t out4[4]) {
    (void)user_ctx;
    uint32_t out_cnt = 4u;
    kern_return_t kr = IOConnectCallMethod((io_connect_t)conn, RDNA4N_SEL_BOCREATE_APP,
                                           NULL, 0u, in, sizeof(*in),
                                           out4, &out_cnt, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        out_cnt = 4u;
        kr = IOConnectCallMethod((io_connect_t)conn, RDNA4N_SEL_BOCREATE,
                                 NULL, 0u, in, sizeof(*in),
                                 out4, &out_cnt, NULL, NULL);
    }
    return (kr == KERN_SUCCESS && out_cnt == 4u) ? 0 : (kr != KERN_SUCCESS ? (int32_t)kr : -1);
}

static int32_t apple_bo_map(void *user_ctx, uint64_t conn, uint32_t handle, uint64_t size,
                            void **out_cpu_ptr) {
    (void)user_ctx;
    mach_vm_address_t addr = 0;
    mach_vm_size_t mapped_sz = 0;
    const kern_return_t kr = IOConnectMapMemory64((io_connect_t)conn, handle, mach_task_self(),
                                                  &addr, &mapped_sz, kIOMapAnywhere);
    if (kr != KERN_SUCCESS || addr == 0 || mapped_sz < size) {
        if (kr == KERN_SUCCESS && addr != 0) {
            (void)IOConnectUnmapMemory64((io_connect_t)conn, handle, mach_task_self(), addr);
        }
        return kr != KERN_SUCCESS ? (int32_t)kr : -1;
    }
    *out_cpu_ptr = (void *)(uintptr_t)addr;
    return 0;
}

static void apple_bo_unmap(void *user_ctx, uint64_t conn, uint32_t handle, void *cpu_ptr, uint64_t size) {
    (void)user_ctx;
    (void)size;
    if (conn != 0ull && cpu_ptr != NULL) {
        (void)IOConnectUnmapMemory64((io_connect_t)conn, handle, mach_task_self(),
                                     (mach_vm_address_t)(uintptr_t)cpu_ptr);
    }
}

static int32_t apple_bo_free(void *user_ctx, uint64_t conn, uint32_t handle) {
    (void)user_ctx;
    uint64_t h = (uint64_t)handle;
    const kern_return_t kr = IOConnectCallScalarMethod((io_connect_t)conn, RDNA4N_SEL_BOFREE,
                                                       &h, 1u, NULL, NULL);
    return (kr == KERN_SUCCESS) ? 0 : (int32_t)kr;
}

static int32_t apple_gem_va(void *user_ctx, uint64_t conn, const struct rdna4n_gem_va *in) {
    (void)user_ctx;
    const kern_return_t kr = IOConnectCallStructMethod((io_connect_t)conn, RDNA4N_SEL_GEMVA,
                                                       in, sizeof(*in), NULL, NULL);
    return (kr == KERN_SUCCESS) ? 0 : (int32_t)kr;
}

static int32_t apple_ctx_op(void *user_ctx, uint64_t conn, const struct rdna4n_ctx *in,
                            struct rdna4n_ctx *out) {
    (void)user_ctx;
    size_t out_sz = sizeof(*out);
    memset(out, 0, sizeof(*out));
    const kern_return_t kr = IOConnectCallStructMethod((io_connect_t)conn, RDNA4N_SEL_CTX,
                                                       in, sizeof(*in), out, &out_sz);
    return (kr == KERN_SUCCESS && out_sz == sizeof(*out)) ? 0 : (kr != KERN_SUCCESS ? (int32_t)kr : -1);
}

static int32_t apple_submit(void *user_ctx, uint64_t conn, const void *cs_buf, uint32_t cs_bytes,
                            uint64_t *out_seq) {
    (void)user_ctx;
    uint64_t seq = 0ull;
    uint32_t out_cnt = 1u;
    const kern_return_t kr = IOConnectCallMethod((io_connect_t)conn, RDNA4N_SEL_SUBMIT,
                                                 NULL, 0u, cs_buf, cs_bytes,
                                                 &seq, &out_cnt, NULL, NULL);
    if (kr != KERN_SUCCESS || out_cnt != 1u) return kr != KERN_SUCCESS ? (int32_t)kr : -1;
    *out_seq = seq;
    return 0;
}

static int32_t apple_wait_seq(void *user_ctx, uint64_t conn, uint64_t seq, uint64_t timeout_ns,
                              uint64_t flags, uint64_t out3[3]) {
    (void)user_ctx;
    uint64_t in[3] = { seq, timeout_ns, flags };
    uint32_t out_cnt = 3u;
    const kern_return_t kr = IOConnectCallScalarMethod((io_connect_t)conn, RDNA4N_SEL_WAITSEQ,
                                                       in, 3u, out3, &out_cnt);
    return (kr == KERN_SUCCESS && out_cnt == 3u) ? 0 : (kr != KERN_SUCCESS ? (int32_t)kr : -1);
}

static int32_t apple_bo_import_host(void *user_ctx, uint64_t conn, uint64_t host_va, uint64_t size,
                                    uint64_t vm_flags, uint64_t gpu_va, uint64_t out4[4]) {
    (void)user_ctx;
    uint64_t in[4] = { host_va, size, vm_flags, gpu_va };
    uint32_t out_cnt = 4u;
    kern_return_t kr = IOConnectCallScalarMethod((io_connect_t)conn, RDNA4N_SEL_BO_IMPORT_HOST_APP,
                                                 in, 4u, out4, &out_cnt);
    if (kr != KERN_SUCCESS) {
        out_cnt = 4u;
        kr = IOConnectCallScalarMethod((io_connect_t)conn, RDNA4N_SEL_BO_IMPORT_HOST,
                                       in, 4u, out4, &out_cnt);
    }
    return (kr == KERN_SUCCESS && out_cnt == 4u) ? 0 : (kr != KERN_SUCCESS ? (int32_t)kr : -1);
}

static int32_t apple_sdma_submit(void *user_ctx, uint64_t conn, const void *sdma_buf, uint32_t sdma_bytes,
                                 struct rdna4n_sdma_submit_out *out_submit) {
    (void)user_ctx;
    size_t out_sz = sizeof(*out_submit);
    memset(out_submit, 0, sizeof(*out_submit));
    const kern_return_t kr = IOConnectCallStructMethod((io_connect_t)conn, RDNA4N_SEL_SDMA_SUBMIT,
                                                       sdma_buf, sdma_bytes, out_submit, &out_sz);
    return (kr == KERN_SUCCESS && out_sz == sizeof(*out_submit)) ? 0 : (kr != KERN_SUCCESS ? (int32_t)kr : -1);
}
#endif

static bool resolve_transport(const struct garnet_vcn5_transport *opt,
                              struct garnet_vcn5_transport *out) {
    memset(out, 0, sizeof(*out));
    if (opt) {
        *out = *opt;
    } else {
        pthread_mutex_lock(&g_transport_lock);
        const bool has_ovr = g_has_override_transport;
        if (has_ovr) *out = g_override_transport;
        pthread_mutex_unlock(&g_transport_lock);
#ifdef __APPLE__
        if (!has_ovr) {
            out->open_session = apple_open_session;
            out->close_session = apple_close_session;
            out->hello = apple_hello;
            out->query_info = apple_query_info;
            out->query_video = apple_query_video;
            out->bo_create = apple_bo_create;
            out->bo_map = apple_bo_map;
            out->bo_unmap = apple_bo_unmap;
            out->bo_free = apple_bo_free;
            out->gem_va = apple_gem_va;
            out->ctx_op = apple_ctx_op;
            out->submit = apple_submit;
            out->wait_seq = apple_wait_seq;
            out->bo_import_host = apple_bo_import_host;
            out->sdma_submit = apple_sdma_submit;
        }
#endif
    }
    return out->open_session && out->close_session && out->hello && out->query_info &&
           out->query_video && out->bo_create && out->bo_map && out->bo_unmap &&
           out->bo_free && out->gem_va && out->ctx_op && out->submit && out->wait_seq;
}

/* ---- Unified-Ring IB & Message Packet Builders ---- */

static inline uint32_t hi32(uint64_t v) { return (uint32_t)(v >> 32); }
static inline uint32_t lo32(uint64_t v) { return (uint32_t)(v & 0xFFFFFFFFull); }
static inline uint64_t align_up_u64(uint64_t v, uint64_t align) {
    return (v + (align - 1ull)) & ~(align - 1ull);
}
static inline uint32_t align_up_u32(uint32_t v, uint32_t align) {
    return (v + (align - 1u)) & ~(align - 1u);
}

static uint32_t decode_stream_type(enum garnet_vcn5_codec codec) {
    switch (codec) {
    case GARNET_VCN5_CODEC_H264: return GARNET_VCN5_DEC_STREAM_AVC;
    case GARNET_VCN5_CODEC_HEVC: return GARNET_VCN5_DEC_STREAM_HEVC;
    case GARNET_VCN5_CODEC_AV1:  return GARNET_VCN5_DEC_STREAM_AV1;
    case GARNET_VCN5_CODEC_VP9:  return GARNET_VCN5_DEC_STREAM_VP9;
    default: return 0u;
    }
}

static uint32_t compute_decode_context_bytes(enum garnet_vcn5_codec codec,
                                             uint32_t width, uint32_t height,
                                             uint32_t bit_depth, uint32_t slots) {
    const uint32_t w_mb = (width + 15u) / 16u;
    const uint32_t h_mb = (height + 15u) / 16u;
    if (codec == GARNET_VCN5_CODEC_AV1) {
        return GARNET_VCN5_DEC_AV1_CTX_BYTES;
    }
    if (codec == GARNET_VCN5_CODEC_HEVC) {
        if (bit_depth == 10u) {
            const uint32_t w_ctb = (w_mb + 3u) / 4u;
            const uint32_t h_ctb = (h_mb + 3u) / 4u;
            const uint32_t left_tile = (4096u / 16u) * 96u + 2u * (((h_mb + 15u) / 16u) * 4096u + 1024u);
            return slots * w_ctb * h_ctb * 256u + left_tile;
        }
        return slots * (w_mb + 15u) * (h_mb + 15u) * 16u + 52u * 1024u;
    }
    const uint32_t even_h_mb = (h_mb + 1u) & ~1u;
    const uint32_t per_slot = align_up_u32(w_mb * even_h_mb * 192u, 256u);
    return slots * per_slot;
}

uint32_t garnet_vcn5_build_common_fence_ib(uint32_t *ib_words, uint32_t max_words,
                                           uint64_t addr, uint32_t value) {
    if (!ib_words || max_words < 9u || addr == 0ull || (addr & 3ull) != 0ull) return 0u;
    ib_words[0] = 16u;
    ib_words[1] = GARNET_VCN5_PKT_ENGINE_INFO;
    ib_words[2] = GARNET_VCN5_ENGINE_COMMON;
    ib_words[3] = 36u;
    ib_words[4] = 20u;
    ib_words[5] = GARNET_VCN5_PKT_COMMON_WRITE32;
    ib_words[6] = lo32(addr);
    ib_words[7] = hi32(addr);
    ib_words[8] = value;
    return 9u;
}

uint32_t garnet_vcn5_build_decode_session_ib(uint32_t *ib_words, uint32_t max_words,
                                             uint32_t *msg_words, uint32_t max_msg_words,
                                             bool destroy, uint32_t session_handle,
                                             enum garnet_vcn5_codec codec,
                                             uint32_t width, uint32_t height,
                                             uint64_t msg_va, uint64_t session_ctx_va) {
    if (!ib_words || !msg_words || max_words < GARNET_VCN5_DEC_SESSION_IB_DW ||
        max_msg_words < GARNET_VCN5_DEC_SESSION_MSG_DW || session_handle == 0u ||
        (msg_va & 255ull) != 0ull || (session_ctx_va & 255ull) != 0ull ||
        msg_va == 0ull || session_ctx_va == 0ull) {
        return 0u;
    }

    const uint32_t stream = decode_stream_type(codec);
    if (!destroy) {
        const uint32_t max_w = (codec == GARNET_VCN5_CODEC_H264) ? 4096u : 8192u;
        const uint32_t max_h = (codec == GARNET_VCN5_CODEC_H264) ? 4096u : 4352u;
        if (stream == 0u || width == 0u || height == 0u || width > max_w || height > max_h)
            return 0u;
    }

    memset(msg_words, 0, GARNET_VCN5_DEC_SESSION_MSG_DW * sizeof(uint32_t));
    msg_words[0] = 40u;
    msg_words[4] = session_handle;
    msg_words[5] = 0u;
    if (!destroy) {
        msg_words[1] = GARNET_VCN5_DEC_SESSION_MSG_DW * 4u;
        msg_words[2] = 1u;
        msg_words[3] = 0u;
        msg_words[6] = 1u;
        msg_words[7] = 40u;
        msg_words[8] = 16u;
        msg_words[9] = 0u;
        msg_words[10] = stream;
        msg_words[11] = 0u;
        msg_words[12] = width;
        msg_words[13] = height;
    } else {
        msg_words[1] = 24u;
        msg_words[2] = 0u;
        msg_words[3] = 2u;
    }

    memset(ib_words, 0, GARNET_VCN5_DEC_SESSION_IB_DW * sizeof(uint32_t));
    ib_words[0] = 16u;
    ib_words[1] = GARNET_VCN5_PKT_ENGINE_INFO;
    ib_words[2] = GARNET_VCN5_ENGINE_DECODE;
    ib_words[3] = GARNET_VCN5_DEC_SESSION_IB_DW * 4u;
    ib_words[4] = 140u;
    ib_words[5] = 1u;
    ib_words[6] = GARNET_VCN5_DEC_FLAG_SESSION_MSG;
    ib_words[7] = hi32(msg_va);
    ib_words[8] = lo32(msg_va);
    ib_words[13] = hi32(session_ctx_va);
    ib_words[14] = lo32(session_ctx_va);
    return GARNET_VCN5_DEC_SESSION_IB_DW;
}

/* Low-level descriptor decode builder retained for unit-level structural framing validation. */
uint32_t garnet_vcn5_build_decode_frame_ib(uint32_t *ib_words, uint32_t max_words,
                                           uint32_t *msg_words, uint32_t max_msg_words,
                                           const struct garnet_vcn5_decode_frame_desc *desc) {
    if (!ib_words || !msg_words || !desc || max_words < GARNET_VCN5_DEC_SESSION_IB_DW) return 0u;
    if (desc->session_handle == 0u || desc->width == 0u || desc->height == 0u ||
        desc->bitstream_bytes == 0u || desc->target_bytes == 0u || desc->codec_ctx_bytes == 0u) {
        return 0u;
    }
    if ((desc->msg_va & 255ull) != 0ull || (desc->session_ctx_va & 255ull) != 0ull ||
        (desc->table_va & 255ull) != 0ull || desc->msg_va == 0ull ||
        desc->target_va == 0ull || desc->session_ctx_va == 0ull || desc->bitstream_va == 0ull ||
        desc->table_va == 0ull ||
        desc->codec_ctx_va != desc->session_ctx_va + GARNET_VCN5_SESSION_CTX_BYTES) {
        return 0u;
    }

    const uint32_t stream = decode_stream_type(desc->codec);
    const uint32_t max_w = (desc->codec == GARNET_VCN5_CODEC_H264) ? 4096u : 8192u;
    const uint32_t max_h = (desc->codec == GARNET_VCN5_CODEC_H264) ? 4096u : 4352u;
    if (stream == 0u || desc->width > max_w || desc->height > max_h) return 0u;

    const bool is_av1 = (desc->codec == GARNET_VCN5_CODEC_AV1);
    const bool is_av1_t3 = is_av1 && desc->av1_tier3;
    const uint32_t codec_msg_type =
        (desc->codec == GARNET_VCN5_CODEC_H264) ? RDECODE_MESSAGE_AVC :
        (desc->codec == GARNET_VCN5_CODEC_HEVC) ? RDECODE_MESSAGE_HEVC :
        (desc->codec == GARNET_VCN5_CODEC_AV1)  ? RDECODE_MESSAGE_AV1 : 0u;
    if (codec_msg_type == 0u) return 0u;

    uint32_t msg_bytes = 0u;
    uint32_t frame_flags = GARNET_VCN5_DEC_FLAG_SCALING;
    if (desc->codec == GARNET_VCN5_CODEC_H264) {
        msg_bytes = GARNET_VCN5_DEC_MSG_AVC_BYTES;
        frame_flags = GARNET_VCN5_DEC_FLAG_SCALING;
    } else if (desc->codec == GARNET_VCN5_CODEC_HEVC) {
        msg_bytes = GARNET_VCN5_DEC_MSG_HEVC_BYTES;
        frame_flags = GARNET_VCN5_DEC_FLAG_SCALING;
    } else {
        msg_bytes = is_av1_t3 ? GARNET_VCN5_DEC_MSG_AV1_T3_BYTES : GARNET_VCN5_DEC_MSG_AV1_BYTES;
        frame_flags = is_av1_t3 ? GARNET_VCN5_DEC_FLAG_AV1_TIER3 : GARNET_VCN5_DEC_FLAG_PROBABILITY;
    }
    if (max_msg_words * 4u < msg_bytes) return 0u;

    const uint32_t sample_bytes = (desc->bit_depth >= 10u) ? 2u : 1u;
    if (desc->y_pitch < desc->width || desc->uv_pitch < (desc->width + 1u) / 2u ||
        desc->chroma_offset < desc->y_pitch * desc->height * sample_bytes ||
        desc->chroma_offset >= desc->target_bytes) {
        return 0u;
    }

    uint32_t ib_words_needed = GARNET_VCN5_DEC_SESSION_IB_DW;
    if (is_av1_t3) {
        if (desc->av1_t3_ref_count > 9u || (desc->target_va & 255ull) != 0ull) return 0u;
        ib_words_needed = 43u + desc->av1_t3_ref_count * 16u;
        if (max_words < ib_words_needed) return 0u;
    }

    const uint32_t decode_off = is_av1_t3 ? 56u : 72u;
    const uint32_t codec_off = is_av1_t3 ? 244u : 428u;

    memset(msg_words, 0, msg_bytes);
    msg_words[0] = 40u;
    msg_words[1] = msg_bytes;
    msg_words[2] = is_av1_t3 ? 2u : 3u;
    msg_words[3] = 1u;
    msg_words[4] = desc->session_handle;
    msg_words[5] = 0u;
    msg_words[6] = RDECODE_MESSAGE_DECODE;
    msg_words[7] = decode_off;
    msg_words[8] = 188u;
    msg_words[9] = 0u;
    msg_words[10] = codec_msg_type;
    msg_words[11] = codec_off;
    msg_words[12] = msg_bytes - codec_off;
    msg_words[13] = 0u;
    if (!is_av1_t3) {
        msg_words[14] = RDECODE_MESSAGE_DYNAMIC_DPB;
        msg_words[15] = 260u;
        msg_words[16] = 168u;
        msg_words[17] = 0u;
    }

    uint32_t *dec = msg_words + decode_off / 4u;
    const uint32_t aligned_h = align_up_u32(desc->height, 64u);
    dec[0] = stream;
    dec[1] = is_av1_t3 ? RDECODE_FLAGS_UNIFIED_DT_MASK : RDECODE_FLAGS_USE_DYNAMIC_DPB_MASK;
    dec[2] = desc->width;
    dec[3] = desc->height;
    dec[4] = desc->bitstream_bytes;
    dec[5] = 0u; /* dynamic DPB: dpb_size = 0 */
    dec[6] = desc->target_bytes;
    dec[9] = desc->codec_ctx_bytes;
    dec[10] = GARNET_VCN5_SESSION_CTX_BYTES;
    dec[17] = frame_flags & ~GARNET_VCN5_DEC_FLAG_SESSION;
    dec[18] = desc->y_pitch;
    dec[19] = aligned_h;
    dec[21] = is_av1_t3 ? RDECODE_SW_MODE_LINEAR : RDECODE_VCN5_256B_D;
    dec[22] = 3u;
    dec[25] = desc->y_pitch;
    dec[26] = desc->uv_pitch;
    dec[28] = RDECODE_SW_MODE_LINEAR;
    dec[29] = 3u;
    dec[36] = desc->chroma_offset;
    dec[40] = 1u;
    dec[41] = desc->uv_pitch;

    if (!is_av1_t3) {
        uint32_t *dpb = msg_words + 260u / 4u;
        if ((desc->dpb_current_va & 255ull) != 0ull || desc->dpb_current_va == 0ull ||
            desc->dpb_array_size > 16u || desc->active_ref_count > desc->dpb_array_size) {
            return 0u;
        }
        dpb[0] = 0u;
        dpb[1] = desc->y_pitch;
        dpb[2] = aligned_h;
        dpb[3] = desc->chroma_offset;
        dpb[4] = desc->uv_pitch;
        dpb[5] = aligned_h / 2u;
        dpb[6] = desc->target_bytes - desc->chroma_offset;
        dpb[7] = is_av1 ? 8u : desc->dpb_array_size;
        dpb[8] = lo32(desc->dpb_current_va);
        dpb[9] = hi32(desc->dpb_current_va);
        for (uint32_t i = 0; i < desc->active_ref_count; ++i) {
            if ((desc->ref_vas[i] & 255ull) != 0ull || desc->ref_vas[i] == 0ull) return 0u;
            dpb[10u + i] = lo32(desc->ref_vas[i]);
            dpb[26u + i] = hi32(desc->ref_vas[i]);
        }
    } else {
        for (uint32_t i = 0; i < desc->av1_t3_ref_count; ++i) {
            if ((desc->av1_t3_luma_vas[i] & 255ull) != 0ull ||
                (desc->av1_t3_chroma_vas[i] & 255ull) != 0ull ||
                desc->av1_t3_slots[i] > 8u) {
                return 0u;
            }
        }
    }

    uint8_t *codec_bytes = (uint8_t *)msg_words + codec_off;
    if (desc->codec == GARNET_VCN5_CODEC_H264) {
        if (desc->current_slot > 16u) return 0u;
        rvcn_dec_message_avc_t *avc = (rvcn_dec_message_avc_t *)codec_bytes;
        avc->chroma_format = 1u;
        avc->num_ref_frames = (uint8_t)desc->dpb_array_size;
        avc->curr_pic_ref_frame_num = desc->active_ref_count;
        avc->decoded_pic_idx = desc->current_slot;
        memset(avc->ref_frame_list, 0xff, sizeof(avc->ref_frame_list));
        for (uint32_t i = 0; i < desc->active_ref_count && i < 16u; ++i) {
            avc->ref_frame_list[i] = desc->ref_slots[i];
        }
    } else if (desc->codec == GARNET_VCN5_CODEC_HEVC) {
        if (desc->current_slot >= 16u) return 0u;
        rvcn_dec_message_hevc_t *hevc = (rvcn_dec_message_hevc_t *)codec_bytes;
        hevc->chroma_format = 1u;
        hevc->bit_depth_luma_minus8 = (uint8_t)((desc->bit_depth >= 10u) ? 2u : 0u);
        hevc->bit_depth_chroma_minus8 = hevc->bit_depth_luma_minus8;
        hevc->sps_max_dec_pic_buffering_minus1 =
            (uint8_t)(desc->dpb_array_size > 0u ? (desc->dpb_array_size - 1u) : 0u);
        hevc->curr_idx = (uint8_t)desc->current_slot;
        memset(hevc->ref_pic_list, 0x7f, sizeof(hevc->ref_pic_list));
        for (uint32_t i = 0; i < desc->active_ref_count && i < 15u; ++i) {
            hevc->ref_pic_list[i] = desc->ref_slots[i];
        }
        memset(hevc->ref_pic_set_st_curr_before, 0xff, 8u);
        memset(hevc->ref_pic_set_st_curr_after, 0xff, 8u);
        memset(hevc->ref_pic_set_lt_curr, 0xff, 8u);
        hevc->p010_mode = (desc->bit_depth >= 10u) ? 1u : 0u;
        hevc->msb_mode = hevc->p010_mode;
    } else if (is_av1) {
        if (desc->current_slot > 8u || desc->av1_tile_cols == 0u || desc->av1_tile_cols > 64u ||
            desc->av1_tile_rows == 0u || desc->av1_tile_rows > 64u ||
            desc->av1_tile_cols * desc->av1_tile_rows > 256u) {
            return 0u;
        }
        rvcn_dec_message_av1_t *av1 = (rvcn_dec_message_av1_t *)codec_bytes;
        av1->curr_pic_idx = (uint8_t)desc->current_slot;
        av1->sb_size = desc->av1_sb_128 ? 1u : 0u;
        av1->tile_cols = (uint8_t)desc->av1_tile_cols;
        av1->tile_rows = (uint8_t)desc->av1_tile_rows;
        av1->tile_size_bytes = 0xffu;
        av1->max_width = desc->width;
        av1->max_height = desc->height;
        av1->width = desc->width;
        av1->height = desc->height;
        av1->superres_upscaled_width = desc->width;
        av1->superres_scale_denominator = 8u;
        av1->bit_depth_luma_minus8 = (uint8_t)((desc->bit_depth >= 10u) ? 2u : 0u);
        av1->bit_depth_chroma_minus8 = av1->bit_depth_luma_minus8;
        av1->p010_mode = (desc->bit_depth >= 10u) ? 1u : 0u;
        av1->msb_mode = av1->p010_mode;
        const uint32_t sb = desc->av1_sb_128 ? 128u : 64u;
        const uint32_t sb_cols = (desc->width + sb - 1u) / sb;
        const uint32_t sb_rows = (desc->height + sb - 1u) / sb;
        for (uint32_t c = 0; c <= desc->av1_tile_cols; ++c) {
            av1->tile_col_start_sb[c] = (c * sb_cols) / desc->av1_tile_cols;
        }
        for (uint32_t r = 0; r <= desc->av1_tile_rows; ++r) {
            av1->tile_row_start_sb[r] = (r * sb_rows) / desc->av1_tile_rows;
        }
        uint8_t next_slot = 0u;
        for (uint32_t i = 0; i < 8u; ++i) {
            if (next_slot == desc->current_slot) ++next_slot;
            av1->ref_frame_map[i] = next_slot++;
        }
        memset(av1->frame_refs, 0x7f, sizeof(av1->frame_refs));
        const uint32_t tile_off = desc->av1_tile_offset;
        const uint32_t tile_sz = desc->av1_tile_size ? desc->av1_tile_size : desc->bitstream_bytes;
        if (tile_off >= desc->bitstream_bytes || tile_sz == 0u ||
            tile_off + tile_sz > desc->bitstream_bytes) {
            return 0u;
        }
        av1->tile_info[0].offset = tile_off;
        av1->tile_info[0].size = tile_sz;
    }

    memset(ib_words, 0, ib_words_needed * sizeof(uint32_t));
    ib_words[0] = 16u;
    ib_words[1] = GARNET_VCN5_PKT_ENGINE_INFO;
    ib_words[2] = GARNET_VCN5_ENGINE_DECODE;
    ib_words[3] = ib_words_needed * 4u;
    ib_words[4] = 140u;
    ib_words[5] = 1u;
    ib_words[6] = frame_flags;
    ib_words[7] = hi32(desc->msg_va);
    ib_words[8] = lo32(desc->msg_va);
    ib_words[11] = hi32(desc->target_va);
    ib_words[12] = lo32(desc->target_va);
    ib_words[13] = hi32(desc->session_ctx_va);
    ib_words[14] = lo32(desc->session_ctx_va);
    ib_words[15] = hi32(desc->bitstream_va);
    ib_words[16] = lo32(desc->bitstream_va);
    ib_words[17] = hi32(desc->codec_ctx_va);
    ib_words[18] = lo32(desc->codec_ctx_va);
    if (is_av1) {
        ib_words[23] = hi32(desc->table_va);
        ib_words[24] = lo32(desc->table_va);
    } else {
        ib_words[27] = hi32(desc->table_va);
        ib_words[28] = lo32(desc->table_va);
    }
    if (is_av1_t3) {
        ib_words[39] = (ib_words_needed - 39u) * 4u;
        ib_words[40] = RDECODE_IB_PARAM_DYNAMIC_REFLIST_BUFFER;
        ib_words[41] = ib_words[39] - 8u;
        ib_words[42] = desc->av1_t3_ref_count;
        const uint32_t luma_bytes = desc->y_pitch * aligned_h * sample_bytes;
        const uint32_t chroma_bytes = desc->uv_pitch * (aligned_h / 2u) * 2u * sample_bytes;
        for (uint32_t i = 0; i < desc->av1_t3_ref_count; ++i) {
            uint32_t *ref = ib_words + 43u + i * 16u;
            ref[0] = desc->av1_t3_slots[i];
            ref[1] = desc->y_pitch;
            ref[2] = aligned_h;
            ref[3] = luma_bytes;
            ref[4] = hi32(desc->av1_t3_luma_vas[i]);
            ref[5] = lo32(desc->av1_t3_luma_vas[i]);
            ref[6] = desc->uv_pitch;
            ref[7] = aligned_h / 2u;
            ref[8] = chroma_bytes;
            ref[9] = hi32(desc->av1_t3_chroma_vas[i]);
            ref[10] = lo32(desc->av1_t3_chroma_vas[i]);
        }
    }
    return ib_words_needed;
}

uint32_t garnet_vcn5_build_encode_session_ib(uint32_t *ib_words, uint32_t max_words,
                                             bool close_session,
                                             enum garnet_vcn5_codec codec,
                                             uint32_t coded_w, uint32_t coded_h,
                                             uint32_t pad_w, uint32_t pad_h,
                                             uint64_t session_ctx_va, uint32_t task_id) {
    if (!close_session) {
        return garnet_vcn5_build_encode_init_rc_ib(ib_words, max_words, codec,
                                                   coded_w, coded_h, pad_w, pad_h,
                                                   session_ctx_va, task_id, NULL);
    }
    if (!ib_words || (session_ctx_va & 255ull) != 0ull || session_ctx_va == 0ull) return 0u;
    if (max_words < 17u) return 0u;

    uint32_t p = 0u;
    ib_words[p++] = 16u;
    ib_words[p++] = GARNET_VCN5_PKT_ENGINE_INFO;
    ib_words[p++] = GARNET_VCN5_ENGINE_ENCODE;
    ib_words[p++] = 0u;

    ib_words[p++] = 24u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_SESSION_INFO;
    ib_words[p++] = GARNET_VCN5_ENC_IFACE_VER;
    ib_words[p++] = hi32(session_ctx_va);
    ib_words[p++] = lo32(session_ctx_va);
    ib_words[p++] = 0u;

    const uint32_t task_idx = p;
    ib_words[p++] = 20u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_TASK_INFO;
    ib_words[p++] = 0u;
    ib_words[p++] = task_id;
    ib_words[p++] = 0u;

    ib_words[p++] = 8u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_CLOSE;

    ib_words[3] = p * 4u;
    ib_words[task_idx + 2u] = (p - task_idx) * 4u;
    return p;
}

bool garnet_vcn5_validate_ib(const uint32_t *words, uint32_t word_count, uint32_t engine_mask) {
    if (!words || word_count < 6u) return false;
    const uint32_t mask = engine_mask ? engine_mask : ((1u << 1) | (1u << 2) | (1u << 3));
    uint32_t offset = 0u;
    while (offset < word_count) {
        if (word_count - offset < 4u) return false;
        const uint32_t *hdr = words + offset;
        if (hdr[0] != 16u || hdr[1] != GARNET_VCN5_PKT_ENGINE_INFO ||
            hdr[2] < 1u || hdr[2] > 3u || (mask & (1u << hdr[2])) == 0u ||
            (hdr[3] & 3u) != 0u) {
            return false;
        }
        const uint32_t frame_words = hdr[3] / 4u;
        if (frame_words < 6u || frame_words > word_count - offset) return false;

        uint32_t sub = 4u;
        while (sub < frame_words) {
            if (frame_words - sub < 2u) return false;
            const uint32_t pkt_bytes = hdr[sub];
            if (pkt_bytes < 8u || (pkt_bytes & 3u) != 0u ||
                pkt_bytes / 4u > frame_words - sub) {
                return false;
            }
            sub += pkt_bytes / 4u;
        }
        if (sub != frame_words) return false;

        if (hdr[2] == GARNET_VCN5_ENGINE_ENCODE) {
            if (frame_words < 17u || hdr[4] != 24u || hdr[5] != 1u ||
                hdr[6] != GARNET_VCN5_ENC_IFACE_VER || hdr[9] != 0u ||
                hdr[10] != 20u || hdr[11] != 2u ||
                hdr[12] != (frame_words - 10u) * 4u || hdr[14] > 1u) {
                return false;
            }
        } else if (hdr[2] == GARNET_VCN5_ENGINE_DECODE) {
            if (frame_words < 39u || hdr[4] != 140u || hdr[5] != 1u) return false;
            const uint64_t msg_va = ((uint64_t)hdr[7] << 32) | hdr[8];
            const uint64_t ctx_va = ((uint64_t)hdr[13] << 32) | hdr[14];
            if (msg_va == 0ull || (msg_va & 255ull) != 0ull ||
                ctx_va == 0ull || (ctx_va & 255ull) != 0ull) {
                return false;
            }
        }
        offset += frame_words;
    }
    return true;
}

/* ---- Low-Level 'GRNT' ABI v2.0 Native VCN 5.0 Client ---- */

struct garnet_vcn5_job_slot {
    bool active;
    uint64_t job_id;
    uint64_t seq;
};

struct garnet_vcn5_va_range {
    uint64_t base;
    uint64_t size;
};

struct garnet_vcn5_client {
    pthread_mutex_t lock;
    pthread_cond_t waiter_cv;
    uint32_t active_waiters;
    bool closing;
    struct garnet_vcn5_transport transport;
    uint64_t conn;
    uint32_t ctx_id;
    struct rdna4n_info info;
    struct rdna4n_video_info video;

    /* Coalescing VA allocator */
    uint64_t va_base;
    uint64_t va_cursor;
    uint64_t va_limit;
    struct garnet_vcn5_va_range va_free[GARNET_VCN5_MAX_VA_FREE];
    uint32_t va_free_count;

    uint64_t next_job_id;
    bool poisoned;
    enum garnet_vcn5_fallback_reason fallback_reason;

    struct garnet_vcn5_bo tracked_bos[GARNET_VCN5_MAX_TRACKED_BOS];
    uint32_t active_bos;
    uint32_t quarantined_bos;
    uint64_t total_bo_allocs;
    uint64_t total_bo_frees;

    struct garnet_vcn5_job_slot jobs[GARNET_VCN5_MAX_OWNER_INFLIGHT];
    uint32_t active_jobs;
    uint64_t total_submits;
    uint64_t total_retires;
    uint64_t total_busy_retries;
};

/* Coalescing VA free-list helpers (caller holds client->lock). */
static uint64_t client_va_alloc_locked(struct garnet_vcn5_client *c, uint64_t size, uint64_t alignment) {
    uint64_t best_idx = UINT64_MAX;
    uint64_t best_waste = UINT64_MAX;

    for (uint32_t i = 0; i < c->va_free_count; ++i) {
        uint64_t r_base = c->va_free[i].base;
        uint64_t r_end = r_base + c->va_free[i].size;
        uint64_t aligned = align_up_u64(r_base, alignment);
        if (aligned >= r_base && aligned <= r_end && (r_end - aligned) >= size) {
            uint64_t waste = (r_end - aligned) - size;
            if (waste < best_waste) {
                best_waste = waste;
                best_idx = i;
                if (waste == 0ull) break;
            }
        }
    }

    if (best_idx != UINT64_MAX) {
        uint32_t idx = (uint32_t)best_idx;
        uint64_t r_base = c->va_free[idx].base;
        uint64_t r_end = r_base + c->va_free[idx].size;
        uint64_t aligned = align_up_u64(r_base, alignment);
        uint64_t alloc_end = aligned + size;

        /* Remove entry */
        for (uint32_t j = idx + 1u; j < c->va_free_count; ++j)
            c->va_free[j - 1u] = c->va_free[j];
        c->va_free_count--;

        /* Re-insert leading/trailing remainders in address-sorted order at idx */
        if (aligned > r_base && c->va_free_count < GARNET_VCN5_MAX_VA_FREE) {
            for (uint32_t j = c->va_free_count; j > idx; --j)
                c->va_free[j] = c->va_free[j - 1u];
            c->va_free[idx].base = r_base;
            c->va_free[idx].size = aligned - r_base;
            c->va_free_count++;
            idx++;
        }
        if (alloc_end < r_end && c->va_free_count < GARNET_VCN5_MAX_VA_FREE) {
            for (uint32_t j = c->va_free_count; j > idx; --j)
                c->va_free[j] = c->va_free[j - 1u];
            c->va_free[idx].base = alloc_end;
            c->va_free[idx].size = r_end - alloc_end;
            c->va_free_count++;
        }
        return aligned;
    }

    /* Fall back to bump from va_cursor */
    const uint64_t va = align_up_u64(c->va_cursor, alignment);
    if (va < c->va_cursor || size > c->va_limit - va) return 0ull;
    c->va_cursor = va + size;
    return va;
}

static void client_va_free_locked(struct garnet_vcn5_client *c, uint64_t base, uint64_t size) {
    if (!base || !size) return;
    /* Reclaim tail directly into va_cursor when possible */
    if (base + size == c->va_cursor) {
        c->va_cursor = base;
        /* Coalesce any free ranges that now touch va_cursor */
        bool merged = true;
        while (merged) {
            merged = false;
            for (uint32_t i = 0; i < c->va_free_count; ++i) {
                if (c->va_free[i].base + c->va_free[i].size == c->va_cursor) {
                    c->va_cursor = c->va_free[i].base;
                    for (uint32_t j = i + 1u; j < c->va_free_count; ++j)
                        c->va_free[j - 1u] = c->va_free[j];
                    c->va_free_count--;
                    merged = true;
                    break;
                }
            }
        }
        return;
    }

    /* Insert sorted and coalesce adjacent ranges */
    uint32_t pos = 0u;
    while (pos < c->va_free_count && c->va_free[pos].base < base) ++pos;
    if (pos > 0u && c->va_free[pos - 1u].base + c->va_free[pos - 1u].size == base) {
        c->va_free[pos - 1u].size += size;
        if (pos < c->va_free_count &&
            c->va_free[pos - 1u].base + c->va_free[pos - 1u].size == c->va_free[pos].base) {
            c->va_free[pos - 1u].size += c->va_free[pos].size;
            for (uint32_t j = pos + 1u; j < c->va_free_count; ++j)
                c->va_free[j - 1u] = c->va_free[j];
            c->va_free_count--;
        }
        return;
    }
    if (pos < c->va_free_count && base + size == c->va_free[pos].base) {
        c->va_free[pos].base = base;
        c->va_free[pos].size += size;
        return;
    }
    if (c->va_free_count < GARNET_VCN5_MAX_VA_FREE) {
        for (uint32_t j = c->va_free_count; j > pos; --j)
            c->va_free[j] = c->va_free[j - 1u];
        c->va_free[pos].base = base;
        c->va_free[pos].size = size;
        c->va_free_count++;
    }
}

static bool probe_connection(const struct garnet_vcn5_transport *t, uint64_t conn,
                             struct rdna4n_info *info_out,
                             struct rdna4n_video_info *video_out,
                             enum garnet_vcn5_fallback_reason *reason_out) {
    uint64_t hello_out[4] = {0};
    if (t->hello(t->user_ctx, conn, (uint64_t)GARNET_NATIVE_ABI_VERSION,
                 (uint64_t)RDNA4N_HELLO_F_MINOR, hello_out) != 0 ||
        (hello_out[0] & 0xFFFFull) != (uint64_t)GARNET_NATIVE_ABI_VERSION) {
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_ABI_MISMATCH;
        return false;
    }
    struct rdna4n_info info;
    memset(&info, 0, sizeof(info));
    if (t->query_info(t->user_ctx, conn, &info) != 0 ||
        info.abi_version != GARNET_NATIVE_ABI_VERSION) {
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_ABI_MISMATCH;
        return false;
    }
    const uint32_t bad_flags = RDNA4N_INFO_HUNG | RDNA4N_INFO_KILL_SWITCH | RDNA4N_INFO_VT_DENIED;
    const uint32_t req_flags = RDNA4N_CAP_VCN_UNIFIED | RDNA4N_CAP_VCN5_MULTI_SUBMIT;
    if ((info.flags & bad_flags) != 0u || (info.flags & req_flags) != req_flags) {
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_NO_CAP_MULTI_SUBMIT;
        return false;
    }
    struct rdna4n_video_info video;
    memset(&video, 0, sizeof(video));
    if (t->query_video(t->user_ctx, conn, &video) != 0 ||
        video.vcn_num_instances == 0u ||
        (video.vcn_flags & RDNA4N_VIDEO_MULTI_SUBMIT) == 0u) {
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_NO_CAP_MULTI_SUBMIT;
        return false;
    }
    if (info_out) *info_out = info;
    if (video_out) *video_out = video;
    if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_NONE;
    return true;
}

enum garnet_vcn5_status garnet_vcn5_client_open(const struct garnet_vcn5_transport *transport_opt,
                                                struct garnet_vcn5_client **out_client,
                                                enum garnet_vcn5_fallback_reason *out_reason) {
    if (out_client) *out_client = NULL;
    if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_NONE;
    if (!out_client) return GARNET_VCN5_ERR_INVALID_ARG;

    if (!garnet_vcn5_native_enabled()) {
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_ENV_DISABLED;
        return GARNET_VCN5_ERR_DISABLED;
    }

    struct garnet_vcn5_transport t;
    if (!resolve_transport(transport_opt, &t)) {
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_OPEN_FAILED;
        return GARNET_VCN5_ERR_OPEN;
    }

    uint64_t conn = 0ull;
    if (t.open_session(t.user_ctx, GARNET_VCN5_SERVICE_NAME, &conn) != 0 || conn == 0ull) {
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_OPEN_FAILED;
        return GARNET_VCN5_ERR_OPEN;
    }

    struct rdna4n_info info;
    struct rdna4n_video_info video;
    enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
    if (!probe_connection(&t, conn, &info, &video, &reason)) {
        t.close_session(t.user_ctx, conn);
        if (out_reason) *out_reason = reason;
        if (reason == GARNET_VCN5_FALLBACK_ABI_MISMATCH) return GARNET_VCN5_ERR_ABI_MISMATCH;
        if (reason == GARNET_VCN5_FALLBACK_NO_CAP_MULTI_SUBMIT) return GARNET_VCN5_ERR_NO_CAP;
        return GARNET_VCN5_ERR_OPEN;
    }

    struct rdna4n_ctx ctx_in;
    struct rdna4n_ctx ctx_out;
    memset(&ctx_in, 0, sizeof(ctx_in));
    memset(&ctx_out, 0, sizeof(ctx_out));
    ctx_in.op = RDNA4N_CTX_OP_ALLOC;
    if (t.ctx_op(t.user_ctx, conn, &ctx_in, &ctx_out) != 0 || ctx_out.op == 0u) {
        t.close_session(t.user_ctx, conn);
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_SESSION_INIT_ERROR;
        return GARNET_VCN5_ERR_OPEN;
    }

    struct garnet_vcn5_client *c = (struct garnet_vcn5_client *)calloc(1, sizeof(*c));
    if (!c) {
        ctx_in.op = RDNA4N_CTX_OP_FREE;
        ctx_in.ctx_id = ctx_out.op;
        (void)t.ctx_op(t.user_ctx, conn, &ctx_in, &ctx_out);
        t.close_session(t.user_ctx, conn);
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_SESSION_INIT_ERROR;
        return GARNET_VCN5_ERR_NO_MEMORY;
    }

    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->waiter_cv, NULL);
    c->transport = t;
    c->conn = conn;
    /* Kernel n1c_ctx() (garnet_session_vm.cpp:1418) returns the allocated context ID in out->op. */
    c->ctx_id = ctx_out.op;
    c->info = info;
    c->video = video;
    const uint64_t va_start =
        (info.va_low_first >= 0x100000ull && info.va_low_first < GARNET_VCN_USER_VA_MAX)
            ? align_up_u64(info.va_low_first, GARNET_VCN5_PAGE_ALIGN)
            : 0x01000000ull;
    const uint64_t va_end =
        (info.va_low_last > va_start && info.va_low_last < GARNET_VCN_USER_VA_MAX)
            ? (info.va_low_last & ~(GARNET_VCN5_PAGE_ALIGN - 1ull))
            : GARNET_VCN_USER_VA_MAX;
    c->va_base = va_start;
    c->va_cursor = c->va_base;
    c->va_limit = va_end;
    c->next_job_id = 1ull;

    *out_client = c;
    return GARNET_VCN5_OK;
}

static void free_tracked_bo_locked(struct garnet_vcn5_client *c, struct garnet_vcn5_bo *bo) {
    if (!bo || !bo->active) return;
    if (!bo->quarantined) {
        if (bo->mapped_va && bo->gpu_va != 0ull) {
            struct rdna4n_gem_va va_unmap;
            memset(&va_unmap, 0, sizeof(va_unmap));
            va_unmap.operation = RDNA4N_VA_OP_UNMAP;
            va_unmap.handle = bo->handle;
            va_unmap.va_address = bo->gpu_va;
            va_unmap.map_size = bo->size;
            (void)c->transport.gem_va(c->transport.user_ctx, c->conn, &va_unmap);
            client_va_free_locked(c, bo->gpu_va, bo->size);
            bo->mapped_va = false;
        }
        if (bo->mapped_cpu && bo->cpu_ptr != NULL) {
            c->transport.bo_unmap(c->transport.user_ctx, c->conn, bo->handle, bo->cpu_ptr, bo->size);
            bo->mapped_cpu = false;
            bo->cpu_ptr = NULL;
        }
        if (bo->handle != 0u) {
            (void)c->transport.bo_free(c->transport.user_ctx, c->conn, bo->handle);
            bo->handle = 0u;
        }
        c->total_bo_frees++;
    }
    if (bo->tracker_index < GARNET_VCN5_MAX_TRACKED_BOS &&
        c->tracked_bos[bo->tracker_index].active) {
        memset(&c->tracked_bos[bo->tracker_index], 0, sizeof(c->tracked_bos[bo->tracker_index]));
        if (c->active_bos > 0u) c->active_bos--;
    }
    memset(bo, 0, sizeof(*bo));
}

static void quarantine_tracked_bo_locked(struct garnet_vcn5_client *c, struct garnet_vcn5_bo *bo) {
    if (!bo || !bo->active) return;
    /* Intentionally skip GEM_VA(UNMAP) and BOFREE so a wedged/timed-out VCN DMA cannot hit an
     * unmapped VA (MMHUB VM fault) or freed pages (DMA UAF). Kernel close_session() tears down
     * the address space after engine reset/drain. */
    if (!bo->quarantined) {
        bo->quarantined = true;
        c->quarantined_bos++;
    }
    if (bo->tracker_index < GARNET_VCN5_MAX_TRACKED_BOS &&
        c->tracked_bos[bo->tracker_index].active) {
        c->tracked_bos[bo->tracker_index].quarantined = true;
        c->tracked_bos[bo->tracker_index].active = false;
        if (c->active_bos > 0u) c->active_bos--;
    }
    memset(bo, 0, sizeof(*bo));
}

void garnet_vcn5_client_close(struct garnet_vcn5_client *client) {
    if (!client) return;
    pthread_mutex_lock(&client->lock);
    client->closing = true;
    while (client->active_waiters > 0u)
        pthread_cond_wait(&client->waiter_cv, &client->lock);
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_TRACKED_BOS; ++i) {
        if (client->tracked_bos[i].active) {
            struct garnet_vcn5_bo copy = client->tracked_bos[i];
            if (client->active_jobs > 0u && client->poisoned)
                quarantine_tracked_bo_locked(client, &copy);
            else
                free_tracked_bo_locked(client, &copy);
        }
    }
    if (client->ctx_id != 0u) {
        struct rdna4n_ctx ctx_in;
        struct rdna4n_ctx ctx_out;
        memset(&ctx_in, 0, sizeof(ctx_in));
        memset(&ctx_out, 0, sizeof(ctx_out));
        ctx_in.op = RDNA4N_CTX_OP_FREE;
        ctx_in.ctx_id = client->ctx_id;
        (void)client->transport.ctx_op(client->transport.user_ctx, client->conn, &ctx_in, &ctx_out);
        client->ctx_id = 0u;
    }
    if (client->conn != 0ull) {
        client->transport.close_session(client->transport.user_ctx, client->conn);
        client->conn = 0ull;
    }
    pthread_mutex_unlock(&client->lock);
    pthread_cond_destroy(&client->waiter_cv);
    pthread_mutex_destroy(&client->lock);
    free(client);
}

enum garnet_vcn5_status garnet_vcn5_bo_alloc(struct garnet_vcn5_client *client,
                                             uint64_t size, uint64_t alignment,
                                             uint64_t domains, uint64_t domain_flags,
                                             uint32_t vm_flags,
                                             struct garnet_vcn5_bo *out_bo) {
    if (!client || !out_bo || size == 0ull) return GARNET_VCN5_ERR_INVALID_ARG;
    memset(out_bo, 0, sizeof(*out_bo));

    const uint64_t eff_align = (alignment < GARNET_VCN5_PAGE_ALIGN)
                                   ? GARNET_VCN5_PAGE_ALIGN
                                   : align_up_u64(alignment, GARNET_VCN5_PAGE_ALIGN);
    const uint64_t aligned_sz = align_up_u64(size, GARNET_VCN5_PAGE_ALIGN);

    pthread_mutex_lock(&client->lock);
    if (client->poisoned) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_POISONED;
    }

    uint32_t slot = GARNET_VCN5_MAX_TRACKED_BOS;
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_TRACKED_BOS; ++i) {
        if (!client->tracked_bos[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == GARNET_VCN5_MAX_TRACKED_BOS) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_NO_MEMORY;
    }

    struct rdna4n_gem_create_in create_in;
    memset(&create_in, 0, sizeof(create_in));
    create_in.bo_size = aligned_sz;
    create_in.alignment = eff_align;
    create_in.domains = domains ? domains : RDNA4N_GEM_DOMAIN_GTT;
    create_in.domain_flags = domain_flags;
    uint64_t out4[4] = {0};
    /* Kernel n1c_bo_create() returns out4 = { handle, size, domain, placement }. */
    if (client->transport.bo_create(client->transport.user_ctx, client->conn,
                                    &create_in, out4) != 0 ||
        out4[0] == 0ull || out4[0] >= RDNA4N_MAX_BOS || out4[1] < aligned_sz) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_BO_ALLOC;
    }

    const uint64_t bo_size = align_up_u64(out4[1], GARNET_VCN5_PAGE_ALIGN);
    const uint64_t va = client_va_alloc_locked(client, bo_size, eff_align);
    if (va == 0ull) {
        (void)client->transport.bo_free(client->transport.user_ctx, client->conn, (uint32_t)out4[0]);
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_VA_MAP;
    }

    struct garnet_vcn5_bo bo;
    memset(&bo, 0, sizeof(bo));
    bo.handle = (uint32_t)out4[0];
    bo.size = bo_size;
    bo.domain = (uint32_t)out4[2];
    bo.placement = (uint32_t)out4[3];
    bo.gpu_va = va;
    bo.tracker_index = slot;
    bo.active = true;

    struct rdna4n_gem_va va_map;
    memset(&va_map, 0, sizeof(va_map));
    va_map.operation = RDNA4N_VA_OP_MAP;
    va_map.handle = bo.handle;
    va_map.flags = vm_flags ? vm_flags : (RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE);
    va_map.va_address = bo.gpu_va;
    va_map.offset_in_bo = 0ull;
    va_map.map_size = bo.size;
    if (client->transport.gem_va(client->transport.user_ctx, client->conn, &va_map) != 0) {
        (void)client->transport.bo_free(client->transport.user_ctx, client->conn, bo.handle);
        client_va_free_locked(client, va, bo_size);
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_VA_MAP;
    }
    bo.mapped_va = true;

    if ((domain_flags & RDNA4N_GEM_CPU_ACCESS_REQUIRED) != 0ull) {
        void *ptr = NULL;
        if (client->transport.bo_map(client->transport.user_ctx, client->conn,
                                     bo.handle, bo.size, &ptr) != 0 ||
            ptr == NULL) {
            va_map.operation = RDNA4N_VA_OP_UNMAP;
            (void)client->transport.gem_va(client->transport.user_ctx, client->conn, &va_map);
            (void)client->transport.bo_free(client->transport.user_ctx, client->conn, bo.handle);
            client_va_free_locked(client, va, bo_size);
            pthread_mutex_unlock(&client->lock);
            return GARNET_VCN5_ERR_BO_ALLOC;
        }
        bo.cpu_ptr = ptr;
        bo.mapped_cpu = true;
    }

    client->tracked_bos[slot] = bo;
    client->active_bos++;
    client->total_bo_allocs++;
    *out_bo = bo;
    pthread_mutex_unlock(&client->lock);
    return GARNET_VCN5_OK;
}

enum garnet_vcn5_status garnet_vcn5_bo_import_host(struct garnet_vcn5_client *client,
                                                   uint64_t host_va, uint64_t size,
                                                   uint32_t vm_flags,
                                                   struct garnet_vcn5_bo *out_bo) {
    if (!client || !out_bo || host_va == 0ull || size == 0ull)
        return GARNET_VCN5_ERR_INVALID_ARG;
    memset(out_bo, 0, sizeof(*out_bo));

    /* Strictly match kernel native_hostimport_pure.h page-alignment & size ceiling;
     * round non-page-multiple IOSurface alloc sizes (e.g. 4K NV12 0xBDD800 -> 0xBDE000) up to 4 KiB. */
    const uint64_t aligned_size = garnet_vt_import_size(size, GARNET_VCN5_PAGE_ALIGN);
    if ((host_va & (GARNET_VCN5_PAGE_ALIGN - 1ull)) != 0ull ||
        aligned_size == 0ull || aligned_size > (uint64_t)RDNA4N_IMPORT_MAX_BO ||
        host_va > UINT64_MAX - aligned_size) {
        return GARNET_VCN5_ERR_INVALID_ARG;
    }
    size = aligned_size;

    pthread_mutex_lock(&client->lock);
    if (client->poisoned) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_POISONED;
    }
    if (!client->transport.bo_import_host) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_NO_CAP;
    }

    uint32_t slot = GARNET_VCN5_MAX_TRACKED_BOS;
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_TRACKED_BOS; ++i) {
        if (!client->tracked_bos[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == GARNET_VCN5_MAX_TRACKED_BOS) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_NO_MEMORY;
    }

    const uint64_t va = client_va_alloc_locked(client, size, GARNET_VCN5_PAGE_ALIGN);
    if (va == 0ull) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_VA_MAP;
    }

    const uint64_t eff_vm_flags =
        (uint64_t)(vm_flags ? vm_flags : (RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE)) &
        ~(uint64_t)RDNA4N_VM_PAGE_PRT;
    uint64_t out4[4] = {0};
    /* Kernel n1c_bo_import_host returns out4 = { handle, size, canonical_gpu_va, RDNA4N_PLACED_HOST_IMPORT }. */
    if (client->transport.bo_import_host(client->transport.user_ctx, client->conn,
                                         host_va, size, eff_vm_flags, va, out4) != 0 ||
        out4[0] == 0ull || out4[0] >= RDNA4N_MAX_BOS || out4[1] < size ||
        (out4[2] != 0ull && out4[2] != va)) {
        if (out4[0] != 0ull && out4[0] < RDNA4N_MAX_BOS) {
            struct rdna4n_gem_va va_unmap;
            memset(&va_unmap, 0, sizeof(va_unmap));
            va_unmap.operation = RDNA4N_VA_OP_UNMAP;
            va_unmap.handle = (uint32_t)out4[0];
            va_unmap.va_address = out4[2] ? out4[2] : va;
            va_unmap.map_size = size;
            (void)client->transport.gem_va(client->transport.user_ctx, client->conn, &va_unmap);
            (void)client->transport.bo_free(client->transport.user_ctx, client->conn, (uint32_t)out4[0]);
        }
        client_va_free_locked(client, va, size);
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_BO_ALLOC;
    }

    struct garnet_vcn5_bo bo;
    memset(&bo, 0, sizeof(bo));
    bo.handle = (uint32_t)out4[0];
    bo.size = size;
    bo.domain = RDNA4N_GEM_DOMAIN_GTT;
    bo.placement = (uint32_t)out4[3];
    bo.gpu_va = va;
    bo.tracker_index = slot;
    bo.mapped_va = true;
    bo.mapped_cpu = false;
    bo.host_imported = true;
    bo.active = true;

    client->tracked_bos[slot] = bo;
    client->active_bos++;
    client->total_bo_allocs++;
    *out_bo = bo;
    pthread_mutex_unlock(&client->lock);
    return GARNET_VCN5_OK;
}

void garnet_vcn5_bo_free(struct garnet_vcn5_client *client, struct garnet_vcn5_bo *bo) {
    if (!client || !bo || !bo->active) return;
    pthread_mutex_lock(&client->lock);
    free_tracked_bo_locked(client, bo);
    pthread_mutex_unlock(&client->lock);
}

void garnet_vcn5_bo_quarantine(struct garnet_vcn5_client *client, struct garnet_vcn5_bo *bo) {
    if (!client || !bo || !bo->active) return;
    pthread_mutex_lock(&client->lock);
    quarantine_tracked_bo_locked(client, bo);
    pthread_mutex_unlock(&client->lock);
}

static void reap_completed_jobs_locked(struct garnet_vcn5_client *client) {
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
        if (!client->jobs[i].active) continue;
        uint64_t out3[3] = {1ull, 0ull, 0ull};
        const int32_t rc = client->transport.wait_seq(client->transport.user_ctx, client->conn,
                                                      client->jobs[i].seq, 0ull, 0ull, out3);
        if (rc == 0 && out3[0] == 0ull) {
            client->jobs[i].active = false;
            client->jobs[i].job_id = 0ull;
            client->jobs[i].seq = 0ull;
            if (client->active_jobs > 0u) client->active_jobs--;
            client->total_retires++;
        }
    }
}

enum garnet_vcn5_status garnet_vcn5_client_submit_ib(struct garnet_vcn5_client *client,
                                                     const struct garnet_vcn5_bo *ib_bo,
                                                     uint32_t ib_dwords,
                                                     uint64_t *out_job_id) {
    if (!client || !ib_bo || !ib_bo->active || !ib_bo->mapped_va || ib_dwords == 0u || !out_job_id) {
        return GARNET_VCN5_ERR_INVALID_ARG;
    }
    *out_job_id = 0ull;
    if ((uint64_t)ib_dwords * 4ull > ib_bo->size) return GARNET_VCN5_ERR_INVALID_IB;
    if (ib_bo->cpu_ptr != NULL &&
        !garnet_vcn5_validate_ib((const uint32_t *)ib_bo->cpu_ptr, ib_dwords,
                                 (1u << 1) | (1u << 2) | (1u << 3))) {
        return GARNET_VCN5_ERR_INVALID_IB;
    }

    pthread_mutex_lock(&client->lock);
    if (client->poisoned) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_POISONED;
    }

    if (client->active_jobs >= GARNET_VCN5_MAX_OWNER_INFLIGHT) {
        reap_completed_jobs_locked(client);
    }

    uint32_t free_slot = GARNET_VCN5_MAX_OWNER_INFLIGHT;
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
        if (!client->jobs[i].active) {
            free_slot = i;
            break;
        }
    }
    if (free_slot == GARNET_VCN5_MAX_OWNER_INFLIGHT) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_BUSY;
    }

    struct {
        struct rdna4n_cs_in hdr;
        struct rdna4n_cs_ib ib;
    } cs;
    memset(&cs, 0, sizeof(cs));
    cs.hdr.abi = GARNET_NATIVE_ABI_VERSION;
    cs.hdr.ctx_id = client->ctx_id;
    cs.hdr.num_ibs = 1u;
    cs.hdr.flags = 0u; /* VCN unified rejects RDNA4N_CS_HAS_FENCE */
    cs.ib.va_start = ib_bo->gpu_va;
    cs.ib.ib_bytes = ib_dwords * 4u;
    cs.ib.ip_type = RDNA4N_HW_IP_VCN_UNIFIED;
    cs.ib.ip_instance = 0u;
    cs.ib.ring = 0u;

    uint64_t seq = 0ull;
    int32_t rc = client->transport.submit(client->transport.user_ctx, client->conn,
                                          &cs, (uint32_t)sizeof(cs), &seq);
    if (rc != 0 && is_busy_rc(rc)) {
        /* Transient kernel queue backpressure (kIOReturnBusy): NEVER poison client! */
        client->total_busy_retries++;
        reap_completed_jobs_locked(client);
        rc = client->transport.submit(client->transport.user_ctx, client->conn,
                                      &cs, (uint32_t)sizeof(cs), &seq);
        if (rc != 0 && is_busy_rc(rc)) {
            pthread_mutex_unlock(&client->lock);
            return GARNET_VCN5_ERR_BUSY;
        }
    }
    if (rc != 0 || seq == 0ull) {
        client->poisoned = true;
        client->fallback_reason = GARNET_VCN5_FALLBACK_SUBMIT_ERROR;
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_SUBMIT;
    }

    const uint64_t job_id = client->next_job_id++;
    client->jobs[free_slot].active = true;
    client->jobs[free_slot].job_id = job_id;
    client->jobs[free_slot].seq = seq;
    client->active_jobs++;
    client->total_submits++;
    *out_job_id = job_id;
    pthread_mutex_unlock(&client->lock);
    return GARNET_VCN5_OK;
}

enum garnet_vcn5_status garnet_vcn5_client_wait_job(struct garnet_vcn5_client *client,
                                                    uint64_t job_id,
                                                    uint64_t timeout_ns,
                                                    bool *out_done) {
    if (out_done) *out_done = false;
    if (!client || job_id == 0ull) return GARNET_VCN5_ERR_INVALID_ARG;

    pthread_mutex_lock(&client->lock);
    uint32_t idx = GARNET_VCN5_MAX_OWNER_INFLIGHT;
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
        if (client->jobs[i].active && client->jobs[i].job_id == job_id) {
            idx = i;
            break;
        }
    }
    if (idx == GARNET_VCN5_MAX_OWNER_INFLIGHT) {
        const bool already_retired = (job_id < client->next_job_id);
        pthread_mutex_unlock(&client->lock);
        if (out_done) *out_done = already_retired;
        return already_retired ? GARNET_VCN5_OK : GARNET_VCN5_ERR_INVALID_ARG;
    }

    const uint64_t seq = client->jobs[idx].seq;
    const uint64_t conn = client->conn;
    const struct garnet_vcn5_transport transport = client->transport;
    const uint64_t eff_timeout = (timeout_ns > RDNA4N_WAIT_CAP_NS) ? RDNA4N_WAIT_CAP_NS : timeout_ns;

    /* Unlock mutex across blocking wait_seq so concurrent submits are never stalled. */
    client->active_waiters++;
    pthread_mutex_unlock(&client->lock);

    uint64_t out3[3] = {1ull, 0ull, 0ull};
    const int32_t rc = transport.wait_seq(transport.user_ctx, conn, seq, eff_timeout, 0ull, out3);

    pthread_mutex_lock(&client->lock);
    if (client->active_waiters > 0u) client->active_waiters--;
    if (client->active_waiters == 0u && client->closing)
        pthread_cond_broadcast(&client->waiter_cv);

    /* Re-locate slot in case another thread retired it while unlocked */
    idx = GARNET_VCN5_MAX_OWNER_INFLIGHT;
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
        if (client->jobs[i].active && client->jobs[i].job_id == job_id) {
            idx = i;
            break;
        }
    }

    if (rc != 0) {
        client->poisoned = true;
        client->fallback_reason = GARNET_VCN5_FALLBACK_WAIT_ERROR;
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_WAIT;
    }

    if (out3[0] == 0ull) {
        if (idx < GARNET_VCN5_MAX_OWNER_INFLIGHT) {
            client->jobs[idx].active = false;
            client->jobs[idx].job_id = 0ull;
            client->jobs[idx].seq = 0ull;
            if (client->active_jobs > 0u) client->active_jobs--;
            client->total_retires++;
        }
        if (out_done) *out_done = true;
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_OK;
    }

    if (eff_timeout > 0ull) {
        client->poisoned = true;
        client->fallback_reason = GARNET_VCN5_FALLBACK_TIMEOUT;
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_TIMEOUT;
    }

    if (out_done) *out_done = false;
    pthread_mutex_unlock(&client->lock);
    return GARNET_VCN5_OK;
}

enum garnet_vcn5_status garnet_vcn5_client_flush(struct garnet_vcn5_client *client,
                                                 uint64_t timeout_ns) {
    if (!client) return GARNET_VCN5_ERR_INVALID_ARG;
    const uint64_t eff_timeout = timeout_ns ? timeout_ns : GARNET_VCN5_DEFAULT_TIMEOUT_NS;

    for (;;) {
        uint64_t job_id = 0ull;
        pthread_mutex_lock(&client->lock);
        for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
            if (client->jobs[i].active) {
                job_id = client->jobs[i].job_id;
                break;
            }
        }
        pthread_mutex_unlock(&client->lock);
        if (job_id == 0ull) return GARNET_VCN5_OK;

        bool done = false;
        const enum garnet_vcn5_status st =
            garnet_vcn5_client_wait_job(client, job_id, eff_timeout, &done);
        if (st != GARNET_VCN5_OK) return st;
    }
}

void garnet_vcn5_client_get_stats(const struct garnet_vcn5_client *client,
                                  struct garnet_vcn5_stats *out_stats) {
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!client) return;
    pthread_mutex_lock((pthread_mutex_t *)&client->lock);
    out_stats->active_bos = client->active_bos;
    out_stats->quarantined_bos = client->quarantined_bos;
    out_stats->active_jobs = client->active_jobs;
    out_stats->vcn_instances = client->video.vcn_num_instances;
    out_stats->vcn_flags = client->video.vcn_flags;
    out_stats->total_bo_allocs = client->total_bo_allocs;
    out_stats->total_bo_frees = client->total_bo_frees;
    out_stats->total_submits = client->total_submits;
    out_stats->total_retires = client->total_retires;
    out_stats->total_busy_retries = client->total_busy_retries;
    out_stats->fallback_reason = client->fallback_reason;
    pthread_mutex_unlock((pthread_mutex_t *)&client->lock);
}

const struct rdna4n_video_info *garnet_vcn5_client_video_info(const struct garnet_vcn5_client *client) {
    return client ? &client->video : NULL;
}

/* ---- High-Level Multi-Concurrent VCN 5.0 Session (Real Codecs, Pooled BOs, Quarantine) ---- */

enum garnet_vcn5_zc_mode {
    GARNET_VCN5_ZC_NONE = 0,   /* CPU row-copy fallback from target_bo.cpu_ptr */
    GARNET_VCN5_ZC_DIRECT = 1, /* Direct VCN DT writeback into imported_target_bo (0 memcpy) */
    GARNET_VCN5_ZC_SDMA = 2,   /* VCN -> staging/DPB BO, then SDMA linear copy -> imported_target_bo */
};

struct garnet_vcn5_session_slot {
    bool in_use;
    bool reserved;
    bool is_encode;
    bool is_idr;
    bool prepend_param_sets;
    bool show_output;
    int8_t readback_slot;       /* >= 0 when VCN decoded into dpb_slot_bos[] or av1_linear_slot_bos[] */
    bool readback_from_dpb;     /* true -> dpb_slot_bos[readback_slot]; false -> av1_linear_slot_bos[] */
    enum garnet_vcn5_zc_mode zc_mode;
    uint64_t fence;
    uint64_t job_id;
    /* Persistent pooled BOs (reused across frames; freed on session_close or quarantined on timeout) */
    struct garnet_vcn5_bo ib_bo;
    struct garnet_vcn5_bo msg_bo;
    struct garnet_vcn5_bo table_bo;
    struct garnet_vcn5_bo bs_bo;
    struct garnet_vcn5_bo target_bo;
    struct garnet_vcn5_bo fb_bo;
    struct garnet_vcn5_bo sdma_ib_bo;
    /* Per-job host-imported output surface BO (unmapped & freed immediately on retire or quarantined on timeout) */
    struct garnet_vcn5_bo imported_target_bo;
    size_t imported_plane0_offset;
    uint64_t sdma_src_gpu_va;
    /* Per-job completion destination */
    void *output_buf;
    uint32_t dst_y_pitch;
    uint32_t dst_uv_pitch;
    size_t dst_chroma_offset;
    garnet_vcn5_copy_output_fn copy_output_cb;
    garnet_vcn5_release_output_fn release_output_cb;
    void *copy_output_ctx;
    uint32_t out_width;
    uint32_t out_height;
    uint32_t out_y_pitch;
    uint32_t out_uv_pitch;
    uint32_t out_chroma_offset;
    uint32_t out_bit_depth;
    uint64_t job_timeout_ns;
    uint8_t *out_bitstream;
    size_t out_bitstream_capacity;
    uint32_t enc_bs_size;
    /* Pre-serialized Annex-B SPS/PPS(/VPS) header for IDR frames when prepend_param_sets=true */
    uint8_t param_hdr[512];
    size_t param_hdr_bytes;
};

struct garnet_vcn5_retired_entry {
    bool valid;
    uint64_t fence;
    enum garnet_vcn5_status status;
    size_t encoded_bytes;
};

struct garnet_vcn5_session {
    pthread_mutex_t lock;
    pthread_cond_t waiter_cv;
    uint32_t active_waiters;
    bool closing;
    struct garnet_vcn5_client *client;
    struct garnet_vcn5_profile_desc profile;
    uint32_t session_handle;
    uint32_t task_counter;
    uint32_t enc_frame_num;
    int32_t enc_poc;
    uint16_t enc_idr_id;
    uint32_t enc_recon_idx;
    bool enc_has_ref;
    uint32_t enc_last_ref_idx;
    uint32_t codec_ctx_bytes;
    uint32_t dpb_slot_count;
    /* Fixed session DPB geometry (preserved across RPR/downsize; reallocated on upsize) */
    uint32_t dpb_y_pitch;
    uint32_t dpb_uv_pitch;
    uint32_t dpb_aligned_h;
    uint32_t dpb_luma_bytes;
    uint32_t dpb_chroma_bytes;
    uint32_t dpb_slot_bytes;
    uint32_t enc_dpb_pitch;
    uint64_t enc_dpb_luma_bytes;
    uint64_t enc_dpb_chroma_bytes;
    uint64_t enc_dpb_meta_bytes;
    struct garnet_vcn5_bo session_ctx_bo;
    struct garnet_vcn5_bo session_ib_bo;
    struct garnet_vcn5_bo session_msg_bo;
    struct garnet_vcn5_bo dpb_slot_bos[17];
    struct garnet_vcn5_bo av1_linear_slot_bos[9]; /* Tier-2 linear DT shadows for AV1 show_existing_frame */
    bool av1_slot_linear_in_dpb[9];               /* true when slot linear pixels live in dpb_slot_bos[] (Tier-3) */
    struct garnet_vcn5_bo enc_recon_bos[2];
    struct garnet_vcn5_session_slot slots[GARNET_VCN5_MAX_OWNER_INFLIGHT];
    struct garnet_vcn5_retired_entry retired[GARNET_VCN5_RETIRED_CACHE_LEN];
    uint32_t retired_head;
    uint64_t next_fence;
    uint64_t total_zero_copy_direct;
    uint64_t total_zero_copy_sdma;
    uint64_t total_cpu_copy_fallbacks;
    bool session_initialized;
    bool poisoned;
    bool wedged;
    enum garnet_vcn5_fallback_reason fallback_reason;
};

/* Place GPU-only DPB / recon reference buffers in VRAM (unconditionally zeroed by kernel,
 * no CPU map) so concurrent 4K10 sessions do not exhaust the 4 GiB global GTT/sysmem cap. */
static enum garnet_vcn5_status alloc_vcn_gpu_bo(struct garnet_vcn5_client *client,
                                                uint64_t size,
                                                uint64_t align,
                                                struct garnet_vcn5_bo *out_bo) {
    enum garnet_vcn5_status st = garnet_vcn5_bo_alloc(
        client, size, align, RDNA4N_GEM_DOMAIN_VRAM, RDNA4N_GEM_NO_CPU_ACCESS,
        RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE, out_bo);
    if (st == GARNET_VCN5_OK) return GARNET_VCN5_OK;
    st = garnet_vcn5_bo_alloc(
        client, size, align, RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED,
        RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE, out_bo);
    if (st == GARNET_VCN5_OK && out_bo->cpu_ptr) {
        memset(out_bo->cpu_ptr, 0, (size_t)size);
    }
    return st;
}

static enum garnet_vcn5_status ensure_pooled_bo_flags(struct garnet_vcn5_client *c,
                                                      struct garnet_vcn5_bo *bo,
                                                      uint64_t min_size,
                                                      uint64_t align,
                                                      uint32_t vm_flags) {
    if (bo->active && bo->size >= min_size) return GARNET_VCN5_OK;
    if (bo->active) garnet_vcn5_bo_free(c, bo);
    return garnet_vcn5_bo_alloc(c, min_size, align, RDNA4N_GEM_DOMAIN_GTT,
                                RDNA4N_GEM_CPU_ACCESS_REQUIRED,
                                vm_flags, bo);
}

static enum garnet_vcn5_status ensure_pooled_bo(struct garnet_vcn5_client *c,
                                                struct garnet_vcn5_bo *bo,
                                                uint64_t min_size,
                                                uint64_t align) {
    return ensure_pooled_bo_flags(c, bo, min_size, align,
                                  RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE);
}

static void release_slot_callbacks(struct garnet_vcn5_session_slot *s) {
    if (s->release_output_cb) {
        garnet_vcn5_release_output_fn rel = s->release_output_cb;
        void *ctx = s->copy_output_ctx;
        s->release_output_cb = NULL;
        s->copy_output_cb = NULL;
        s->copy_output_ctx = NULL;
        rel(ctx);
    } else {
        s->copy_output_cb = NULL;
        s->copy_output_ctx = NULL;
    }
}

static void clear_slot_job_state(struct garnet_vcn5_session_slot *s) {
    release_slot_callbacks(s);
    s->in_use = false;
    s->reserved = false;
    s->is_encode = false;
    s->is_idr = false;
    s->prepend_param_sets = false;
    s->show_output = false;
    s->readback_slot = -1;
    s->readback_from_dpb = false;
    s->zc_mode = GARNET_VCN5_ZC_NONE;
    s->fence = 0ull;
    s->job_id = 0ull;
    s->imported_plane0_offset = 0u;
    s->sdma_src_gpu_va = 0ull;
    s->output_buf = NULL;
    s->dst_y_pitch = 0u;
    s->dst_uv_pitch = 0u;
    s->dst_chroma_offset = 0u;
    s->job_timeout_ns = 0ull;
    s->out_bitstream = NULL;
    s->out_bitstream_capacity = 0u;
    s->enc_bs_size = 0u;
    s->param_hdr_bytes = 0u;
}

static void destroy_slot_bos(struct garnet_vcn5_client *c, struct garnet_vcn5_session_slot *s, bool quarantine) {
    clear_slot_job_state(s);
    void (*fn)(struct garnet_vcn5_client *, struct garnet_vcn5_bo *) =
        quarantine ? garnet_vcn5_bo_quarantine : garnet_vcn5_bo_free;
    fn(c, &s->imported_target_bo);
    fn(c, &s->sdma_ib_bo);
    fn(c, &s->ib_bo);
    fn(c, &s->msg_bo);
    fn(c, &s->table_bo);
    fn(c, &s->bs_bo);
    fn(c, &s->target_bo);
    fn(c, &s->fb_bo);
}

static void record_retired_locked(struct garnet_vcn5_session *session, uint64_t fence,
                                  enum garnet_vcn5_status status, size_t encoded_bytes) {
    uint32_t idx = session->retired_head % GARNET_VCN5_RETIRED_CACHE_LEN;
    session->retired[idx].valid = true;
    session->retired[idx].fence = fence;
    session->retired[idx].status = status;
    session->retired[idx].encoded_bytes = encoded_bytes;
    session->retired_head = (session->retired_head + 1u) % GARNET_VCN5_RETIRED_CACHE_LEN;
}

static bool lookup_retired_locked(const struct garnet_vcn5_session *session, uint64_t fence,
                                  enum garnet_vcn5_status *out_status, size_t *out_encoded) {
    for (uint32_t i = 0; i < GARNET_VCN5_RETIRED_CACHE_LEN; ++i) {
        if (session->retired[i].valid && session->retired[i].fence == fence) {
            if (out_status) *out_status = session->retired[i].status;
            if (out_encoded) *out_encoded = session->retired[i].encoded_bytes;
            return true;
        }
    }
    return false;
}

/* ---- SDMA v7.0 Zero-CPU 2-Plane Linear Copy Builder & Executor ---- */

static uint32_t emit_sdma_linear_range(uint32_t *words, uint32_t pos, uint32_t max_words,
                                       uint64_t src_va, uint64_t dst_va, uint64_t total_bytes) {
    uint64_t copied = 0ull;
    while (copied < total_bytes) {
        if (pos + GARNET_VCN5_SDMA_COPY_PKT_DW > max_words) return 0u;
        uint64_t rem = total_bytes - copied;
        uint32_t chunk = (rem > GARNET_VCN5_SDMA_COPY_MAX_BYTES)
                             ? GARNET_VCN5_SDMA_COPY_MAX_BYTES
                             : (uint32_t)rem;
        const uint64_t s_va = src_va + copied;
        const uint64_t d_va = dst_va + copied;
        words[pos++] = GARNET_VCN5_SDMA_OP_COPY |
                       (GARNET_VCN5_SDMA_SUBOP_LINEAR << 8) |
                       GARNET_VCN5_SDMA_HDR_CPV;
        words[pos++] = chunk - 1u;
        words[pos++] = 0u;
        words[pos++] = lo32(s_va);
        words[pos++] = hi32(s_va);
        words[pos++] = lo32(d_va);
        words[pos++] = hi32(d_va);
        words[pos++] = 0u;
        copied += chunk;
    }
    return pos;
}

static uint32_t compute_sdma_nv12_ib_dwords(uint32_t src_y_stride, uint32_t src_uv_stride,
                                            uint32_t dst_y_stride, uint32_t dst_uv_stride,
                                            uint32_t width, uint32_t height, uint32_t sample_bytes) {
    if (!width || !height || (sample_bytes != 1u && sample_bytes != 2u)) return 0u;
    const uint32_t y_row_bytes = width * sample_bytes;
    const uint32_t uv_row_bytes = ((width + 1u) / 2u) * 2u * sample_bytes;
    const uint32_t uv_rows = (height + 1u) / 2u;
    uint32_t pkts = 0u;

    if (src_y_stride == dst_y_stride) {
        const uint64_t total_y = (uint64_t)src_y_stride * (height - 1u) + y_row_bytes;
        pkts += (uint32_t)((total_y + GARNET_VCN5_SDMA_COPY_MAX_BYTES - 1ull) /
                           GARNET_VCN5_SDMA_COPY_MAX_BYTES);
    } else {
        pkts += height;
    }
    if (src_uv_stride == dst_uv_stride) {
        const uint64_t total_uv = (uint64_t)src_uv_stride * (uv_rows - 1u) + uv_row_bytes;
        pkts += (uint32_t)((total_uv + GARNET_VCN5_SDMA_COPY_MAX_BYTES - 1ull) /
                           GARNET_VCN5_SDMA_COPY_MAX_BYTES);
    } else {
        pkts += uv_rows;
    }
    return pkts * GARNET_VCN5_SDMA_COPY_PKT_DW;
}

static uint32_t build_sdma_nv12_copy_ib(uint32_t *words, uint32_t max_words,
                                        uint64_t src_va, uint32_t src_y_stride,
                                        uint32_t src_uv_stride, uint32_t src_chroma_off,
                                        uint64_t dst_va, uint32_t dst_y_stride,
                                        uint32_t dst_uv_stride, size_t dst_chroma_off,
                                        uint32_t width, uint32_t height, uint32_t sample_bytes) {
    if (!words || !src_va || !dst_va || !width || !height) return 0u;
    const uint32_t y_row_bytes = width * sample_bytes;
    const uint32_t uv_row_bytes = ((width + 1u) / 2u) * 2u * sample_bytes;
    const uint32_t uv_rows = (height + 1u) / 2u;
    if (src_y_stride < y_row_bytes || dst_y_stride < y_row_bytes ||
        src_uv_stride < uv_row_bytes || dst_uv_stride < uv_row_bytes)
        return 0u;

    uint32_t pos = 0u;
    if (src_y_stride == dst_y_stride) {
        const uint64_t total_y = (uint64_t)src_y_stride * (height - 1u) + y_row_bytes;
        pos = emit_sdma_linear_range(words, pos, max_words, src_va, dst_va, total_y);
        if (pos == 0u) return 0u;
    } else {
        for (uint32_t r = 0u; r < height; ++r) {
            pos = emit_sdma_linear_range(words, pos, max_words,
                                         src_va + (uint64_t)r * src_y_stride,
                                         dst_va + (uint64_t)r * dst_y_stride,
                                         y_row_bytes);
            if (pos == 0u) return 0u;
        }
    }

    const uint64_t src_uv_va = src_va + src_chroma_off;
    const uint64_t dst_uv_va = dst_va + dst_chroma_off;
    if (src_uv_stride == dst_uv_stride) {
        const uint64_t total_uv = (uint64_t)src_uv_stride * (uv_rows - 1u) + uv_row_bytes;
        pos = emit_sdma_linear_range(words, pos, max_words, src_uv_va, dst_uv_va, total_uv);
        if (pos == 0u) return 0u;
    } else {
        for (uint32_t r = 0u; r < uv_rows; ++r) {
            pos = emit_sdma_linear_range(words, pos, max_words,
                                         src_uv_va + (uint64_t)r * src_uv_stride,
                                         dst_uv_va + (uint64_t)r * dst_uv_stride,
                                         uv_row_bytes);
            if (pos == 0u) return 0u;
        }
    }
    return pos;
}

static bool client_supports_sdma_copy(const struct garnet_vcn5_client *c) {
    return c && c->transport.sdma_submit != NULL &&
           (c->info.flags & RDNA4N_CAP_ASYNC_SDMA) != 0u;
}

static enum garnet_vcn5_status ensure_av1_linear_slot_bo_locked(struct garnet_vcn5_session *session,
                                                                uint32_t slot) {
    if (!session || slot >= 9u) return GARNET_VCN5_ERR_INVALID_ARG;
    const uint64_t slot_sz = align_up_u64(session->dpb_slot_bytes, GARNET_VCN5_PAGE_ALIGN);
    struct garnet_vcn5_bo *bo = &session->av1_linear_slot_bos[slot];
    if (bo->active && bo->size >= slot_sz) return GARNET_VCN5_OK;
    if (bo->active) garnet_vcn5_bo_free(session->client, bo);
    /* Place Tier-2 linear shadow in VRAM when SDMA readback is available (zero GTT pressure);
     * fall back to CPU-mapped GTT only on transports without SDMA. */
    if (client_supports_sdma_copy(session->client)) {
        return alloc_vcn_gpu_bo(session->client, slot_sz, GARNET_VCN5_PAGE_ALIGN, bo);
    }
    enum garnet_vcn5_status st = garnet_vcn5_bo_alloc(
        session->client, slot_sz, GARNET_VCN5_PAGE_ALIGN,
        RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED,
        RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE, bo);
    if (st == GARNET_VCN5_OK && bo->cpu_ptr) {
        memset(bo->cpu_ptr, 0, (size_t)slot_sz);
    }
    return st;
}

/* Submit and wait for a GPU-side SDMA linear copy into imported_target_bo (caller holds session->lock).
 * Returns GARNET_VCN5_OK on success, GARNET_VCN5_ERR_TIMEOUT / GARNET_VCN5_ERR_WAIT if GPU may still
 * be reading/writing (caller MUST quarantine), or GARNET_VCN5_ERR_SUBMIT / ERR_BO_ALLOC if safe to fall back. */
static enum garnet_vcn5_status session_exec_sdma_copy_locked(
    struct garnet_vcn5_session *session,
    struct garnet_vcn5_session_slot *s,
    uint64_t src_va, uint32_t src_y_stride, uint32_t src_uv_stride, uint32_t src_chroma_off,
    uint64_t dst_va, uint32_t dst_y_stride, uint32_t dst_uv_stride, size_t dst_chroma_off,
    uint32_t width, uint32_t height, uint32_t sample_bytes, uint64_t timeout_ns) {
    struct garnet_vcn5_client *c = session->client;
    if (!client_supports_sdma_copy(c)) return GARNET_VCN5_ERR_NO_CAP;

    const uint32_t need_dw = compute_sdma_nv12_ib_dwords(
        src_y_stride, src_uv_stride, dst_y_stride, dst_uv_stride, width, height, sample_bytes);
    if (need_dw == 0u) return GARNET_VCN5_ERR_INVALID_ARG;
    const uint64_t need_bytes = align_up_u64((uint64_t)need_dw * 4ull, GARNET_VCN5_PAGE_ALIGN);

    enum garnet_vcn5_status st = ensure_pooled_bo_flags(
        c, &s->sdma_ib_bo, need_bytes, GARNET_VCN5_PAGE_ALIGN,
        RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE | RDNA4N_VM_PAGE_EXECUTABLE);
    if (st != GARNET_VCN5_OK || !s->sdma_ib_bo.cpu_ptr) return st != GARNET_VCN5_OK ? st : GARNET_VCN5_ERR_BO_ALLOC;

    const uint32_t built_dw = build_sdma_nv12_copy_ib(
        (uint32_t *)s->sdma_ib_bo.cpu_ptr, (uint32_t)(s->sdma_ib_bo.size / 4ull),
        src_va, src_y_stride, src_uv_stride, src_chroma_off,
        dst_va, dst_y_stride, dst_uv_stride, dst_chroma_off,
        width, height, sample_bytes);
    if (built_dw == 0u) return GARNET_VCN5_ERR_INVALID_IB;

    struct {
        struct rdna4n_sdma_submit_in hdr;
        struct rdna4n_cs_ib ib;
    } req;
    memset(&req, 0, sizeof(req));
    req.hdr.abi = GARNET_NATIVE_ABI_VERSION;
    req.hdr.ctx_id = c->ctx_id;
    req.hdr.slot_index = RDNA4N_SDMA_SLOT_ANY;
    req.hdr.num_ibs = 1u;
    req.hdr.num_waits = 0u;
    req.hdr.flags = RDNA4N_SDMA_SUBMIT_F_GCR_SYNC;
    req.ib.va_start = s->sdma_ib_bo.gpu_va;
    req.ib.ib_bytes = built_dw * 4u;
    req.ib.ip_type = RDNA4N_HW_IP_SDMA;

    struct rdna4n_sdma_submit_out out_sub;
    memset(&out_sub, 0, sizeof(out_sub));
    int32_t rc = c->transport.sdma_submit(c->transport.user_ctx, c->conn,
                                          &req, (uint32_t)sizeof(req), &out_sub);
    if (rc != 0 || out_sub.seqno == 0ull) {
        return GARNET_VCN5_ERR_SUBMIT;
    }

    const uint64_t eff_tmo = (timeout_ns && timeout_ns <= RDNA4N_WAIT_CAP_NS)
                                 ? timeout_ns
                                 : RDNA4N_WAIT_CAP_NS;
    uint64_t out3[3] = {1ull, 0ull, 0ull};
    rc = c->transport.wait_seq(c->transport.user_ctx, c->conn, out_sub.seqno, eff_tmo, 0ull, out3);
    if (rc != 0) {
        return GARNET_VCN5_ERR_WAIT;
    }
    if (out3[0] != 0ull) {
        return GARNET_VCN5_ERR_TIMEOUT;
    }
    return GARNET_VCN5_OK;
}

static bool copy_decode_output_cpu(const uint8_t *src,
                                   uint32_t width, uint32_t height,
                                   uint32_t src_y_pitch, uint32_t src_uv_pitch,
                                   uint32_t src_chroma_offset, uint32_t bit_depth,
                                   void *output_buf, uint32_t dst_y_pitch,
                                   uint32_t dst_uv_pitch, size_t dst_chroma_offset,
                                   garnet_vcn5_copy_output_fn copy_cb, void *copy_ctx) {
    if (!src) return false;
    if (output_buf != NULL) {
        uint8_t *dst = (uint8_t *)output_buf;
        const uint32_t sample_bytes = (bit_depth >= 10u) ? 2u : 1u;
        const uint32_t y_row_bytes = width * sample_bytes;
        const uint32_t uv_row_bytes = ((width + 1u) / 2u) * 2u * sample_bytes;
        const uint32_t src_y_stride = src_y_pitch * sample_bytes;
        const uint32_t src_uv_stride = src_uv_pitch * 2u * sample_bytes;
        const uint32_t uv_rows = (height + 1u) / 2u;

        for (uint32_t r = 0u; r < height; ++r) {
            memcpy(dst + (size_t)r * dst_y_pitch,
                   src + (size_t)r * src_y_stride,
                   y_row_bytes);
        }
        for (uint32_t r = 0u; r < uv_rows; ++r) {
            memcpy(dst + dst_chroma_offset + (size_t)r * dst_uv_pitch,
                   src + (size_t)src_chroma_offset + (size_t)r * src_uv_stride,
                   uv_row_bytes);
        }
        return true;
    }
    if (copy_cb != NULL) {
        return copy_cb(copy_ctx, src, width, height, src_y_pitch, src_uv_pitch,
                       src_chroma_offset, bit_depth);
    }
    return true;
}

/* Copy linear Y+UV pixels from a GPU slot BO (VRAM or GTT) into CPU output_buf / copy_output_cb:
 * uses direct CPU pointer when mapped, or stages through CPU-mapped s->target_bo via SDMA v7. */
static enum garnet_vcn5_status copy_gpu_linear_slot_to_cpu_locked(
    struct garnet_vcn5_session *session,
    struct garnet_vcn5_session_slot *s,
    const struct garnet_vcn5_bo *src_bo,
    uint32_t width, uint32_t height,
    uint32_t src_y_pitch, uint32_t src_uv_pitch,
    uint32_t src_chroma_off, uint32_t bit_depth,
    void *output_buf, uint32_t dst_y_pitch, uint32_t dst_uv_pitch, size_t dst_chroma_off,
    garnet_vcn5_copy_output_fn copy_cb, void *copy_ctx, uint64_t timeout_ns) {
    if (!session || !s || !src_bo || !src_bo->active) return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
    if (output_buf == NULL && copy_cb == NULL) return GARNET_VCN5_OK;

    if (src_bo->cpu_ptr != NULL) {
        if (copy_decode_output_cpu((const uint8_t *)src_bo->cpu_ptr,
                                   width, height, src_y_pitch, src_uv_pitch,
                                   src_chroma_off, bit_depth,
                                   output_buf, dst_y_pitch, dst_uv_pitch, dst_chroma_off,
                                   copy_cb, copy_ctx)) {
            session->total_cpu_copy_fallbacks++;
            return GARNET_VCN5_OK;
        }
        return GARNET_VCN5_ERR_WAIT;
    }

    if (!client_supports_sdma_copy(session->client)) {
        return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
    }

    const uint64_t tgt_alloc = align_up_u64(session->dpb_slot_bytes, GARNET_VCN5_PAGE_ALIGN);
    enum garnet_vcn5_status st = ensure_pooled_bo(
        session->client, &s->target_bo, tgt_alloc, GARNET_VCN5_PAGE_ALIGN);
    if (st != GARNET_VCN5_OK || !s->target_bo.cpu_ptr) {
        return (st != GARNET_VCN5_OK) ? st : GARNET_VCN5_ERR_BO_ALLOC;
    }

    const uint32_t sample_bytes = (bit_depth >= 10u) ? 2u : 1u;
    const uint32_t src_y_stride = src_y_pitch * sample_bytes;
    const uint32_t src_uv_stride = src_uv_pitch * 2u * sample_bytes;
    st = session_exec_sdma_copy_locked(
        session, s,
        src_bo->gpu_va, src_y_stride, src_uv_stride, src_chroma_off,
        s->target_bo.gpu_va, src_y_stride, src_uv_stride, src_chroma_off,
        width, height, sample_bytes, timeout_ns);
    if (st == GARNET_VCN5_ERR_TIMEOUT || st == GARNET_VCN5_ERR_WAIT) {
        session->poisoned = true;
        session->wedged = true;
        session->fallback_reason = (st == GARNET_VCN5_ERR_TIMEOUT)
                                       ? GARNET_VCN5_FALLBACK_TIMEOUT
                                       : GARNET_VCN5_FALLBACK_WAIT_ERROR;
        garnet_vcn5_bo_quarantine(session->client, &s->sdma_ib_bo);
        return st;
    }
    if (st != GARNET_VCN5_OK) {
        return st;
    }

    if (copy_decode_output_cpu((const uint8_t *)s->target_bo.cpu_ptr,
                               width, height, src_y_pitch, src_uv_pitch,
                               src_chroma_off, bit_depth,
                               output_buf, dst_y_pitch, dst_uv_pitch, dst_chroma_off,
                               copy_cb, copy_ctx)) {
        session->total_cpu_copy_fallbacks++;
        return GARNET_VCN5_OK;
    }
    return GARNET_VCN5_ERR_WAIT;
}

/* Complete a slot whose GPU fence has signaled (caller holds session->lock). */
static enum garnet_vcn5_status finalize_slot_locked(struct garnet_vcn5_session *session,
                                                    struct garnet_vcn5_session_slot *s,
                                                    size_t *out_encoded_bytes) {
    enum garnet_vcn5_status final_st = GARNET_VCN5_OK;
    size_t encoded = 0u;
    bool quarantine_import = false;

    if (!s->is_encode) {
        if (!s->show_output) {
            /* Hidden AV1 reference frame: DPB / linear shadow already populated by VCN. */
        } else if (s->zc_mode == GARNET_VCN5_ZC_DIRECT) {
            /* VCN wrote decoded Y+UV planes directly into host-imported IOSurface BO — zero CPU copy! */
            session->total_zero_copy_direct++;
        } else if (s->zc_mode == GARNET_VCN5_ZC_SDMA) {
            const uint32_t sample_bytes = (s->out_bit_depth >= 10u) ? 2u : 1u;
            const uint32_t src_y_stride = s->out_y_pitch * sample_bytes;
            const uint32_t src_uv_stride = s->out_uv_pitch * 2u * sample_bytes;
            const uint64_t dst_va = s->imported_target_bo.gpu_va + s->imported_plane0_offset;
            const enum garnet_vcn5_status sdma_st = session_exec_sdma_copy_locked(
                session, s,
                s->sdma_src_gpu_va, src_y_stride, src_uv_stride, s->out_chroma_offset,
                dst_va, s->dst_y_pitch, s->dst_uv_pitch, s->dst_chroma_offset,
                s->out_width, s->out_height, sample_bytes, s->job_timeout_ns);
            if (sdma_st == GARNET_VCN5_OK) {
                session->total_zero_copy_sdma++;
            } else if (sdma_st == GARNET_VCN5_ERR_TIMEOUT || sdma_st == GARNET_VCN5_ERR_WAIT) {
                /* SDMA was accepted by GPU and wedged/timed out: quarantine imported & SDMA IB BOs! */
                quarantine_import = true;
                session->poisoned = true;
                session->wedged = true;
                session->fallback_reason = (sdma_st == GARNET_VCN5_ERR_TIMEOUT)
                                               ? GARNET_VCN5_FALLBACK_TIMEOUT
                                               : GARNET_VCN5_FALLBACK_WAIT_ERROR;
                garnet_vcn5_bo_quarantine(session->client, &s->sdma_ib_bo);
                final_st = sdma_st;
            } else {
                const uint8_t *cpu_src = NULL;
                if (s->readback_slot < 0) {
                    cpu_src = (const uint8_t *)s->target_bo.cpu_ptr;
                } else if ((uint32_t)s->readback_slot < session->dpb_slot_count) {
                    const struct garnet_vcn5_bo *rb = s->readback_from_dpb
                        ? &session->dpb_slot_bos[s->readback_slot]
                        : &session->av1_linear_slot_bos[s->readback_slot];
                    cpu_src = (const uint8_t *)rb->cpu_ptr;
                }
                if (cpu_src != NULL && (s->output_buf != NULL || s->copy_output_cb != NULL)) {
                    /* Fail-closed CPU row-copy fallback when SDMA submit was refused before GPU execution. */
                    if (copy_decode_output_cpu(cpu_src,
                                               s->out_width, s->out_height,
                                               s->out_y_pitch, s->out_uv_pitch,
                                               s->out_chroma_offset, s->out_bit_depth,
                                               s->output_buf, s->dst_y_pitch,
                                               s->dst_uv_pitch, s->dst_chroma_offset,
                                               s->copy_output_cb, s->copy_output_ctx)) {
                        session->total_cpu_copy_fallbacks++;
                    } else {
                        final_st = GARNET_VCN5_ERR_WAIT;
                    }
                } else {
                    final_st = sdma_st;
                }
            }
        } else {
            if (s->output_buf != NULL || s->copy_output_cb != NULL) {
                if (s->readback_slot >= 0 && (uint32_t)s->readback_slot < session->dpb_slot_count) {
                    const struct garnet_vcn5_bo *rb = s->readback_from_dpb
                        ? &session->dpb_slot_bos[s->readback_slot]
                        : &session->av1_linear_slot_bos[s->readback_slot];
                    final_st = copy_gpu_linear_slot_to_cpu_locked(
                        session, s, rb, s->out_width, s->out_height,
                        s->out_y_pitch, s->out_uv_pitch, s->out_chroma_offset, s->out_bit_depth,
                        s->output_buf, s->dst_y_pitch, s->dst_uv_pitch, s->dst_chroma_offset,
                        s->copy_output_cb, s->copy_output_ctx, s->job_timeout_ns);
                } else if (s->target_bo.cpu_ptr != NULL) {
                    if (copy_decode_output_cpu((const uint8_t *)s->target_bo.cpu_ptr,
                                               s->out_width, s->out_height,
                                               s->out_y_pitch, s->out_uv_pitch,
                                               s->out_chroma_offset, s->out_bit_depth,
                                               s->output_buf, s->dst_y_pitch,
                                               s->dst_uv_pitch, s->dst_chroma_offset,
                                               s->copy_output_cb, s->copy_output_ctx)) {
                        session->total_cpu_copy_fallbacks++;
                    } else {
                        final_st = GARNET_VCN5_ERR_WAIT;
                    }
                } else {
                    final_st = GARNET_VCN5_ERR_WAIT;
                }
            }
        }

        if (s->imported_target_bo.active) {
            if (quarantine_import) {
                garnet_vcn5_bo_quarantine(session->client, &s->imported_target_bo);
            } else {
                garnet_vcn5_bo_free(session->client, &s->imported_target_bo);
            }
        }
    } else {
        if (!s->fb_bo.cpu_ptr || !s->bs_bo.cpu_ptr) {
            final_st = GARNET_VCN5_ERR_WAIT;
        } else {
            uint32_t bs_off = 0u;
            uint32_t bs_written = 0u;
            if (!garnet_vcn5_parse_encode_feedback((const uint32_t *)s->fb_bo.cpu_ptr,
                                                   s->enc_bs_size, &bs_off, &bs_written)) {
                final_st = GARNET_VCN5_ERR_WAIT;
                session->poisoned = true;
                session->fallback_reason = GARNET_VCN5_FALLBACK_WAIT_ERROR;
            } else {
                const size_t hdr_len = (s->prepend_param_sets && s->is_idr) ? s->param_hdr_bytes : 0u;
                const size_t total = hdr_len + (size_t)bs_written;
                if (s->out_bitstream != NULL && total > s->out_bitstream_capacity) {
                    final_st = GARNET_VCN5_ERR_NO_MEMORY;
                } else {
                    if (s->out_bitstream != NULL) {
                        if (hdr_len > 0u)
                            memcpy(s->out_bitstream, s->param_hdr, hdr_len);
                        memcpy(s->out_bitstream + hdr_len,
                               (const uint8_t *)s->bs_bo.cpu_ptr + bs_off, bs_written);
                    }
                    encoded = total;
                }
            }
        }
    }

    const uint64_t retired_fence = s->fence;
    clear_slot_job_state(s);
    record_retired_locked(session, retired_fence, final_st, encoded);
    if (out_encoded_bytes) *out_encoded_bytes = encoded;
    return final_st;
}

static uint64_t vcn5_mono_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ull;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void vcn5_sleep_ns(uint64_t ns) {
    if (ns == 0ull) return;
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    (void)nanosleep(&ts, NULL);
}

static uint32_t vcn5_next_session_handle(void) {
    static _Atomic uint32_t g_session_seq = 0u;
    const uint32_t seq = atomic_fetch_add_explicit(&g_session_seq, 1u, memory_order_relaxed) + 1u;
    const uint32_t pid_hi = ((uint32_t)getpid() & 0xffffu) << 16;
    const uint32_t handle = pid_hi | (seq & 0xffffu);
    return handle ? handle : 0x47524e54u;
}

/* Bounded retry loop for transient kernel kIOReturnBusy (global VCN queue / 8 MMHUB VMID contention).
 * Keeps slot->reserved pinned across temporary unlocks when lock_held && !allow_closing. */
static enum garnet_vcn5_status session_submit_ib_retry_busy(struct garnet_vcn5_session *session,
                                                            const struct garnet_vcn5_bo *ib_bo,
                                                            uint32_t ib_dwords,
                                                            uint64_t timeout_ns,
                                                            bool lock_held,
                                                            bool allow_closing,
                                                            uint64_t *out_job_id) {
    enum garnet_vcn5_status st =
        garnet_vcn5_client_submit_ib(session->client, ib_bo, ib_dwords, out_job_id);
    if (st != GARNET_VCN5_ERR_BUSY) return st;

    const uint64_t budget_ns = timeout_ns ? timeout_ns : GARNET_VCN5_DEFAULT_TIMEOUT_NS;
    const uint64_t start_ns = vcn5_mono_ns();
    uint64_t backoff_ns = 250000ull; /* 250 us -> 500 us -> 1 ms -> 2 ms cap */

    while (st == GARNET_VCN5_ERR_BUSY) {
        const uint64_t now_ns = vcn5_mono_ns();
        const uint64_t elapsed_ns = (now_ns >= start_ns) ? (now_ns - start_ns) : 0ull;
        if (elapsed_ns >= budget_ns) break;
        const uint64_t remaining_ns = budget_ns - elapsed_ns;

        uint64_t oldest = UINT64_MAX;
        if (lock_held && !allow_closing) {
            for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
                if (session->slots[i].in_use && session->slots[i].fence < oldest)
                    oldest = session->slots[i].fence;
            }
            pthread_mutex_unlock(&session->lock);
        }

        if (oldest != UINT64_MAX) {
            bool done = false;
            size_t enc_b = 0u;
            (void)garnet_vcn5_session_query_fence(session, oldest, true, remaining_ns, &done, &enc_b);
        } else {
            const uint64_t nap_ns = (backoff_ns < remaining_ns) ? backoff_ns : remaining_ns;
            vcn5_sleep_ns(nap_ns);
            if (backoff_ns < 2000000ull) {
                backoff_ns <<= 1;
                if (backoff_ns > 2000000ull) backoff_ns = 2000000ull;
            }
        }

        if (lock_held && !allow_closing) {
            pthread_mutex_lock(&session->lock);
            if (session->poisoned || session->closing) return GARNET_VCN5_ERR_POISONED;
        } else if (session->poisoned || (!allow_closing && session->closing)) {
            return GARNET_VCN5_ERR_POISONED;
        }

        st = garnet_vcn5_client_submit_ib(session->client, ib_bo, ib_dwords, out_job_id);
    }
    return st;
}

static enum garnet_vcn5_status session_submit_control_ib_ex(struct garnet_vcn5_session *session,
                                                            uint32_t ib_dwords,
                                                            uint64_t timeout_ns,
                                                            bool lock_held,
                                                            bool allow_closing) {
    uint64_t job_id = 0ull;
    const enum garnet_vcn5_status st = session_submit_ib_retry_busy(
        session, &session->session_ib_bo, ib_dwords, timeout_ns, lock_held, allow_closing, &job_id);
    if (st != GARNET_VCN5_OK) return st;
    bool done = false;
    return garnet_vcn5_client_wait_job(session->client, job_id,
                                       timeout_ns ? timeout_ns : GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done);
}

static enum garnet_vcn5_status session_submit_control_ib(struct garnet_vcn5_session *session,
                                                         uint32_t ib_dwords,
                                                         bool allow_closing) {
    return session_submit_control_ib_ex(session, ib_dwords, GARNET_VCN5_DEFAULT_TIMEOUT_NS,
                                        false, allow_closing);
}

enum garnet_vcn5_status garnet_vcn5_session_open(const struct garnet_vcn5_profile_desc *profile,
                                                 const struct garnet_vcn5_transport *transport_opt,
                                                 struct garnet_vcn5_session **out_session,
                                                 enum garnet_vcn5_fallback_reason *out_reason) {
    if (out_session) *out_session = NULL;
    if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_NONE;
    if (!profile || !out_session) return GARNET_VCN5_ERR_INVALID_ARG;

    struct garnet_vcn5_client *client = NULL;
    enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
    const enum garnet_vcn5_status cst = garnet_vcn5_client_open(transport_opt, &client, &reason);
    if (cst != GARNET_VCN5_OK) {
        if (out_reason) *out_reason = reason;
        return cst;
    }

    const struct rdna4n_video_info *vinfo = garnet_vcn5_client_video_info(client);
    if (!garnet_vcn5_profile_supported(profile, vinfo->vcn_flags, vinfo->vcn_codec_disable_mask, &reason)) {
        garnet_vcn5_client_close(client);
        if (out_reason) *out_reason = reason;
        return (reason == GARNET_VCN5_FALLBACK_NO_CAP_MULTI_SUBMIT)
                   ? GARNET_VCN5_ERR_NO_CAP
                   : GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
    }

    struct garnet_vcn5_session *s = (struct garnet_vcn5_session *)calloc(1, sizeof(*s));
    if (!s) {
        garnet_vcn5_client_close(client);
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_SESSION_INIT_ERROR;
        return GARNET_VCN5_ERR_NO_MEMORY;
    }
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->waiter_cv, NULL);
    s->client = client;
    s->profile = *profile;
    s->session_handle = vcn5_next_session_handle();
    s->task_counter = 1u;
    s->next_fence = 1ull;
    for (uint32_t i = 0u; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i)
        s->slots[i].readback_slot = -1;

    uint64_t ctx_total = GARNET_VCN5_SESSION_CTX_BYTES;
    if (profile->direction == GARNET_VCN5_DIR_DECODE) {
        s->dpb_slot_count = (profile->codec == GARNET_VCN5_CODEC_AV1) ? 9u : 17u;
        s->codec_ctx_bytes = compute_decode_context_bytes(profile->codec, profile->width,
                                                          profile->height, profile->bit_depth,
                                                          s->dpb_slot_count);
        ctx_total += align_up_u64(s->codec_ctx_bytes, GARNET_VCN5_PAGE_ALIGN);
    }

    enum garnet_vcn5_status st =
        garnet_vcn5_bo_alloc(client, ctx_total, GARNET_VCN5_PAGE_ALIGN,
                             RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED,
                             RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE,
                             &s->session_ctx_bo);
    if (st == GARNET_VCN5_OK) {
        st = garnet_vcn5_bo_alloc(client, GARNET_VCN5_SLOT_IB_BYTES, GARNET_VCN5_PAGE_ALIGN,
                                  RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED,
                                  RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE |
                                  RDNA4N_VM_PAGE_EXECUTABLE,
                                  &s->session_ib_bo);
    }
    if (st == GARNET_VCN5_OK && profile->direction == GARNET_VCN5_DIR_DECODE) {
        st = garnet_vcn5_bo_alloc(client, GARNET_VCN5_SLOT_MSG_BYTES, GARNET_VCN5_PAGE_ALIGN,
                                  RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED,
                                  RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE,
                                  &s->session_msg_bo);
    }
    if (st == GARNET_VCN5_OK && profile->direction == GARNET_VCN5_DIR_DECODE) {
        /* Allocate full multi-slot DPB BO pool (H.264/HEVC: 17 slots, AV1: 9 slots) aligned to
         * VCN 5.0 64-row height (ac_vcn_dec.c:2318-2319) and GFX12 ADDR3_256B_2D tile pitch/size. */
        const uint32_t sample_bytes = (profile->bit_depth >= 10u) ? 2u : 1u;
        const uint32_t y_pitch = align_up_u32(profile->width, 256u);
        const uint32_t uv_pitch = y_pitch / 2u;
        const uint32_t aligned_h = align_up_u32(profile->height, 64u);
        const uint64_t luma_b = align_up_u64((uint64_t)y_pitch * aligned_h * sample_bytes, 256ull);
        const uint64_t chroma_b = align_up_u64((uint64_t)uv_pitch * 2ull * (aligned_h / 2u) * sample_bytes, 256ull);
        const uint64_t slot_sz = align_up_u64(luma_b + chroma_b, GARNET_VCN5_PAGE_ALIGN);
        s->dpb_y_pitch = y_pitch;
        s->dpb_uv_pitch = uv_pitch;
        s->dpb_aligned_h = aligned_h;
        s->dpb_luma_bytes = (uint32_t)luma_b;
        s->dpb_chroma_bytes = (uint32_t)chroma_b;
        s->dpb_slot_bytes = (uint32_t)(luma_b + chroma_b);
        for (uint32_t i = 0; i < s->dpb_slot_count && st == GARNET_VCN5_OK; ++i) {
            st = alloc_vcn_gpu_bo(client, slot_sz, GARNET_VCN5_PAGE_ALIGN, &s->dpb_slot_bos[i]);
        }
    } else if (st == GARNET_VCN5_OK && profile->direction == GARNET_VCN5_DIR_ENCODE) {
        /* Allocate 2 ping-pong recon BOs sized strictly to garnet_vcn_ring.cpp:747-796. */
        const uint32_t dpb_sample_bytes = (profile->bit_depth >= 10u) ? 2u : 1u;
        const uint32_t dpb_aligned_w = align_up_u32(profile->width, 64u);
        const uint32_t dpb_aligned_h = align_up_u32(profile->height, 64u);
        const uint32_t min_dpb_pitch = align_up_u32(dpb_aligned_w, 256u);
        const uint32_t min_dpb_h = (dpb_aligned_h < 256u) ? 256u : dpb_aligned_h;
        const uint64_t base_luma = align_up_u64((uint64_t)min_dpb_pitch * min_dpb_h, 256ull);
        const uint64_t base_chroma = align_up_u64(base_luma / 2ull, 256ull);
        const uint64_t luma_bytes = base_luma * dpb_sample_bytes;
        const uint64_t chroma_bytes = base_chroma * dpb_sample_bytes;
        uint32_t meta_raw = GARNET_VCN5_ENC_META_BASE_BYTES;
        if (profile->codec == GARNET_VCN5_CODEC_H264) {
            const uint32_t colloc = (align_up_u32(dpb_aligned_w / 16u, 64u) / 2u) * (dpb_aligned_h / 16u);
            meta_raw += colloc;
        }
        const uint64_t meta_bytes = align_up_u64(meta_raw, 256ull);
        const uint64_t recon_total = align_up_u64(luma_bytes + chroma_bytes + meta_bytes, GARNET_VCN5_PAGE_ALIGN);

        s->enc_dpb_pitch = min_dpb_pitch;
        s->enc_dpb_luma_bytes = luma_bytes;
        s->enc_dpb_chroma_bytes = chroma_bytes;
        s->enc_dpb_meta_bytes = meta_bytes;
        for (uint32_t i = 0; i < 2u && st == GARNET_VCN5_OK; ++i) {
            st = alloc_vcn_gpu_bo(client, recon_total, GARNET_VCN5_PAGE_ALIGN, &s->enc_recon_bos[i]);
        }
    }

    if (st != GARNET_VCN5_OK) {
        garnet_vcn5_session_close(s);
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_SESSION_INIT_ERROR;
        return st;
    }

    if (s->session_ctx_bo.cpu_ptr != NULL) {
        memset(s->session_ctx_bo.cpu_ptr, 0, (size_t)ctx_total);
        /* Initialize VCN 5.0 AV1 default CDF contexts at session_ctx_va + 128 KiB (MIT Mesa). */
        if (profile->direction == GARNET_VCN5_DIR_DECODE &&
            profile->codec == GARNET_VCN5_CODEC_AV1) {
            garnet_vcn5_init_av1_hw_ctx((uint8_t *)s->session_ctx_bo.cpu_ptr + GARNET_VCN5_SESSION_CTX_BYTES,
                                        (size_t)(ctx_total - GARNET_VCN5_SESSION_CTX_BYTES));
        }
    }

    uint32_t init_dw = 0u;
    if (profile->direction == GARNET_VCN5_DIR_DECODE) {
        init_dw = garnet_vcn5_build_decode_session_ib(
            (uint32_t *)s->session_ib_bo.cpu_ptr, (uint32_t)(s->session_ib_bo.size / 4ull),
            (uint32_t *)s->session_msg_bo.cpu_ptr, (uint32_t)(s->session_msg_bo.size / 4ull),
            false, s->session_handle, profile->codec, profile->width, profile->height,
            s->session_msg_bo.gpu_va, s->session_ctx_bo.gpu_va);
    } else {
        const uint32_t align_w = (profile->codec == GARNET_VCN5_CODEC_H264) ? 16u : 64u;
        const uint32_t coded_w = align_up_u32(profile->width, align_w);
        const uint32_t coded_h = align_up_u32(profile->height, 16u);
        init_dw = garnet_vcn5_build_encode_init_rc_ib(
            (uint32_t *)s->session_ib_bo.cpu_ptr, (uint32_t)(s->session_ib_bo.size / 4ull),
            profile->codec, coded_w, coded_h, coded_w - profile->width, coded_h - profile->height,
            s->session_ctx_bo.gpu_va, s->task_counter++, &profile->rc);
    }

    if (init_dw == 0u || (st = session_submit_control_ib(s, init_dw, false)) != GARNET_VCN5_OK) {
        garnet_vcn5_session_close(s);
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_SESSION_INIT_ERROR;
        return (init_dw == 0u) ? GARNET_VCN5_ERR_INVALID_IB : st;
    }

    s->session_initialized = true;
    *out_session = s;
    return GARNET_VCN5_OK;
}

void garnet_vcn5_session_close(struct garnet_vcn5_session *session) {
    if (!session) return;

    /* Drain ALL in-flight jobs BEFORE tearing down any BOs so GPU DMA never faults (Fix #3). */
    bool wedged = false;
    if (session->client) {
        enum garnet_vcn5_status drain_st =
            garnet_vcn5_session_flush(session, GARNET_VCN5_DEFAULT_TIMEOUT_NS);
        if (drain_st != GARNET_VCN5_OK) {
            wedged = true;
        }
    }

    pthread_mutex_lock(&session->lock);
    session->closing = true;
    while (session->active_waiters > 0u)
        pthread_cond_wait(&session->waiter_cv, &session->lock);

    if (session->session_initialized && !session->poisoned && !wedged && session->client) {
        uint32_t close_dw = 0u;
        if (session->profile.direction == GARNET_VCN5_DIR_DECODE) {
            close_dw = garnet_vcn5_build_decode_session_ib(
                (uint32_t *)session->session_ib_bo.cpu_ptr, (uint32_t)(session->session_ib_bo.size / 4ull),
                (uint32_t *)session->session_msg_bo.cpu_ptr, (uint32_t)(session->session_msg_bo.size / 4ull),
                true, session->session_handle, session->profile.codec,
                session->profile.width, session->profile.height,
                session->session_msg_bo.gpu_va, session->session_ctx_bo.gpu_va);
        } else {
            close_dw = garnet_vcn5_build_encode_session_ib(
                (uint32_t *)session->session_ib_bo.cpu_ptr, (uint32_t)(session->session_ib_bo.size / 4ull),
                true, session->profile.codec, 0u, 0u, 0u, 0u,
                session->session_ctx_bo.gpu_va, session->task_counter++);
        }
        if (close_dw > 0u) {
            if (session_submit_control_ib(session, close_dw, true) != GARNET_VCN5_OK)
                wedged = true;
        }
    }

    /* If wedged/timed-out (GPU may still DMA), quarantine all session/slot BOs (0 UNMAP/BOFREE calls!).
     * On clean close OR submit-error (GPU never accepted the IB and all prior jobs drained), free cleanly (0 leaks!). */
    const bool quarantine_all = wedged || session->wedged;
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
        destroy_slot_bos(session->client, &session->slots[i], quarantine_all);
    }

    void (*bo_cleanup)(struct garnet_vcn5_client *, struct garnet_vcn5_bo *) =
        quarantine_all ? garnet_vcn5_bo_quarantine : garnet_vcn5_bo_free;
    for (uint32_t i = 0; i < 17u; ++i)
        bo_cleanup(session->client, &session->dpb_slot_bos[i]);
    for (uint32_t i = 0; i < 9u; ++i)
        bo_cleanup(session->client, &session->av1_linear_slot_bos[i]);
    for (uint32_t i = 0; i < 2u; ++i)
        bo_cleanup(session->client, &session->enc_recon_bos[i]);
    bo_cleanup(session->client, &session->session_msg_bo);
    bo_cleanup(session->client, &session->session_ib_bo);
    bo_cleanup(session->client, &session->session_ctx_bo);

    struct garnet_vcn5_client *client = session->client;
    session->client = NULL;
    pthread_mutex_unlock(&session->lock);

    garnet_vcn5_client_close(client);
    pthread_cond_destroy(&session->waiter_cv);
    pthread_mutex_destroy(&session->lock);
    free(session);
}

/* Reap completed slots (saving encoded_bytes in retired_ring!) and reserve a free slot index atomically. */
static int acquire_session_slot(struct garnet_vcn5_session *session, uint64_t wait_timeout_ns) {
    /* Pass 1: Look for already-free, unreserved slot or poll completed slots non-blockingly. */
    pthread_mutex_lock(&session->lock);
    if (session->poisoned || session->closing) {
        pthread_mutex_unlock(&session->lock);
        return -1;
    }
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
        if (!session->slots[i].in_use && !session->slots[i].reserved) {
            session->slots[i].reserved = true;
            pthread_mutex_unlock(&session->lock);
            return (int)i;
        }
    }

    uint64_t poll_fences[GARNET_VCN5_MAX_OWNER_INFLIGHT];
    uint32_t poll_count = 0u;
    uint64_t oldest_fence = UINT64_MAX;
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
        if (session->slots[i].in_use) {
            poll_fences[poll_count++] = session->slots[i].fence;
            if (session->slots[i].fence < oldest_fence)
                oldest_fence = session->slots[i].fence;
        }
    }
    pthread_mutex_unlock(&session->lock);

    for (uint32_t i = 0; i < poll_count; ++i) {
        bool done = false;
        size_t enc_b = 0u;
        enum garnet_vcn5_status st =
            garnet_vcn5_session_query_fence(session, poll_fences[i], false, 0ull, &done, &enc_b);
        if (st != GARNET_VCN5_OK) return -1;
    }

    pthread_mutex_lock(&session->lock);
    if (session->poisoned || session->closing) {
        pthread_mutex_unlock(&session->lock);
        return -1;
    }
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
        if (!session->slots[i].in_use && !session->slots[i].reserved) {
            session->slots[i].reserved = true;
            pthread_mutex_unlock(&session->lock);
            return (int)i;
        }
    }
    pthread_mutex_unlock(&session->lock);

    /* Pass 2: All 16 slots genuinely active -> backpressure by waiting for oldest fence. */
    if (oldest_fence != UINT64_MAX) {
        bool done = false;
        size_t enc_b = 0u;
        const uint64_t tmo = wait_timeout_ns ? wait_timeout_ns : GARNET_VCN5_DEFAULT_TIMEOUT_NS;
        enum garnet_vcn5_status st =
            garnet_vcn5_session_query_fence(session, oldest_fence, true, tmo, &done, &enc_b);
        if (st != GARNET_VCN5_OK) return -1;
    }

    pthread_mutex_lock(&session->lock);
    if (session->poisoned || session->closing) {
        pthread_mutex_unlock(&session->lock);
        return -1;
    }
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
        if (!session->slots[i].in_use && !session->slots[i].reserved) {
            session->slots[i].reserved = true;
            pthread_mutex_unlock(&session->lock);
            return (int)i;
        }
    }
    pthread_mutex_unlock(&session->lock);
    return -1;
}

/* Resize decode session DPB pool & codec context cleanly on a mid-stream IDR / CVS upsize.
 * Drains all in-flight jobs first so GPU DMA never faults on freed DPB/context BOs. */
static enum garnet_vcn5_status session_resize_decode(struct garnet_vcn5_session *session,
                                                     uint32_t new_w, uint32_t new_h,
                                                     uint64_t timeout_ns) {
    if (!session || !session->client || session->profile.direction != GARNET_VCN5_DIR_DECODE)
        return GARNET_VCN5_ERR_INVALID_ARG;
    if (new_w <= session->profile.width && new_h <= session->profile.height)
        return GARNET_VCN5_OK;

    struct garnet_vcn5_profile_desc next_prof = session->profile;
    next_prof.width = new_w;
    next_prof.height = new_h;
    const struct rdna4n_video_info *vinfo = garnet_vcn5_client_video_info(session->client);
    enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
    if (!garnet_vcn5_profile_supported(&next_prof, vinfo->vcn_flags,
                                       vinfo->vcn_codec_disable_mask, &reason)) {
        return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
    }

    const uint64_t eff_tmo = timeout_ns ? timeout_ns : GARNET_VCN5_DEFAULT_TIMEOUT_NS;
    enum garnet_vcn5_status st = garnet_vcn5_session_flush(session, eff_tmo);
    if (st != GARNET_VCN5_OK) return st;

    pthread_mutex_lock(&session->lock);
    if (session->poisoned || session->closing) {
        pthread_mutex_unlock(&session->lock);
        return GARNET_VCN5_ERR_POISONED;
    }

    /* Tear down previous VCN firmware decode session before releasing its DPB & context BOs. */
    if (session->session_initialized) {
        const uint32_t close_dw = garnet_vcn5_build_decode_session_ib(
            (uint32_t *)session->session_ib_bo.cpu_ptr, (uint32_t)(session->session_ib_bo.size / 4ull),
            (uint32_t *)session->session_msg_bo.cpu_ptr, (uint32_t)(session->session_msg_bo.size / 4ull),
            true, session->session_handle, session->profile.codec,
            session->profile.width, session->profile.height,
            session->session_msg_bo.gpu_va, session->session_ctx_bo.gpu_va);
        if (close_dw > 0u) {
            st = session_submit_control_ib_ex(session, close_dw, eff_tmo, true, false);
            if (st != GARNET_VCN5_OK) {
                session->poisoned = true;
                session->wedged = true;
                session->fallback_reason = GARNET_VCN5_FALLBACK_SESSION_INIT_ERROR;
                pthread_mutex_unlock(&session->lock);
                return st;
            }
        }
        session->session_initialized = false;
    }

    for (uint32_t i = 0; i < 17u; ++i)
        garnet_vcn5_bo_free(session->client, &session->dpb_slot_bos[i]);
    for (uint32_t i = 0; i < 9u; ++i)
        garnet_vcn5_bo_free(session->client, &session->av1_linear_slot_bos[i]);
    memset(session->av1_slot_linear_in_dpb, 0, sizeof(session->av1_slot_linear_in_dpb));
    garnet_vcn5_bo_free(session->client, &session->session_ctx_bo);

    session->profile = next_prof;
    session->session_handle = vcn5_next_session_handle();
    session->codec_ctx_bytes = compute_decode_context_bytes(
        next_prof.codec, new_w, new_h, next_prof.bit_depth, session->dpb_slot_count);
    const uint64_t ctx_total =
        GARNET_VCN5_SESSION_CTX_BYTES + align_up_u64(session->codec_ctx_bytes, GARNET_VCN5_PAGE_ALIGN);

    st = garnet_vcn5_bo_alloc(session->client, ctx_total, GARNET_VCN5_PAGE_ALIGN,
                              RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED,
                              RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE,
                              &session->session_ctx_bo);
    if (st == GARNET_VCN5_OK) {
        const uint32_t sample_bytes = (next_prof.bit_depth >= 10u) ? 2u : 1u;
        const uint32_t y_pitch = align_up_u32(new_w, 256u);
        const uint32_t uv_pitch = y_pitch / 2u;
        const uint32_t aligned_h = align_up_u32(new_h, 64u);
        const uint64_t luma_b = align_up_u64((uint64_t)y_pitch * aligned_h * sample_bytes, 256ull);
        const uint64_t chroma_b = align_up_u64((uint64_t)uv_pitch * 2ull * (aligned_h / 2u) * sample_bytes, 256ull);
        const uint64_t slot_sz = align_up_u64(luma_b + chroma_b, GARNET_VCN5_PAGE_ALIGN);
        session->dpb_y_pitch = y_pitch;
        session->dpb_uv_pitch = uv_pitch;
        session->dpb_aligned_h = aligned_h;
        session->dpb_luma_bytes = (uint32_t)luma_b;
        session->dpb_chroma_bytes = (uint32_t)chroma_b;
        session->dpb_slot_bytes = (uint32_t)(luma_b + chroma_b);
        for (uint32_t i = 0; i < session->dpb_slot_count && st == GARNET_VCN5_OK; ++i) {
            st = alloc_vcn_gpu_bo(session->client, slot_sz, GARNET_VCN5_PAGE_ALIGN,
                                  &session->dpb_slot_bos[i]);
        }
    }
    if (st == GARNET_VCN5_OK && session->session_ctx_bo.cpu_ptr != NULL) {
        memset(session->session_ctx_bo.cpu_ptr, 0, (size_t)ctx_total);
        if (next_prof.codec == GARNET_VCN5_CODEC_AV1) {
            garnet_vcn5_init_av1_hw_ctx(
                (uint8_t *)session->session_ctx_bo.cpu_ptr + GARNET_VCN5_SESSION_CTX_BYTES,
                (size_t)(ctx_total - GARNET_VCN5_SESSION_CTX_BYTES));
        }
    }
    if (st == GARNET_VCN5_OK) {
        const uint32_t init_dw = garnet_vcn5_build_decode_session_ib(
            (uint32_t *)session->session_ib_bo.cpu_ptr, (uint32_t)(session->session_ib_bo.size / 4ull),
            (uint32_t *)session->session_msg_bo.cpu_ptr, (uint32_t)(session->session_msg_bo.size / 4ull),
            false, session->session_handle, next_prof.codec, new_w, new_h,
            session->session_msg_bo.gpu_va, session->session_ctx_bo.gpu_va);
        st = (init_dw == 0u)
                 ? GARNET_VCN5_ERR_INVALID_IB
                 : session_submit_control_ib_ex(session, init_dw, eff_tmo, true, false);
    }
    if (st != GARNET_VCN5_OK) {
        session->poisoned = true;
        session->fallback_reason = GARNET_VCN5_FALLBACK_SESSION_INIT_ERROR;
        pthread_mutex_unlock(&session->lock);
        return st;
    }

    session->session_initialized = true;
    pthread_mutex_unlock(&session->lock);
    return GARNET_VCN5_OK;
}

static bool compute_direct_dt_surface(const struct garnet_vcn5_session *session,
                                      uint64_t imp_target_va, uint64_t imp_target_bytes,
                                      uint32_t width, uint32_t height, uint32_t sample_bytes,
                                      uint32_t dst_y_stride, uint32_t dst_uv_stride,
                                      size_t dst_chroma_off, bool av1_tier3,
                                      struct garnet_vcn5_dec_surface_desc *out_surf) {
    if (!session || !out_surf || !imp_target_va || !imp_target_bytes || imp_target_bytes > UINT32_MAX)
        return false;
    if ((imp_target_va & 255ull) != 0ull || (dst_y_stride & 255u) != 0u ||
        (dst_uv_stride & 255u) != 0u || (dst_chroma_off & 255u) != 0u)
        return false;
    if ((dst_y_stride % sample_bytes) != 0u || (dst_uv_stride % (2u * sample_bytes)) != 0u)
        return false;

    const uint32_t dt_y_pitch = dst_y_stride / sample_bytes;
    const uint32_t dt_uv_pitch = dst_uv_stride / (2u * sample_bytes);
    const uint32_t dt_y_rows = av1_tier3 ? align_up_u32(height, 16u / sample_bytes) : height;
    const uint32_t dt_uv_rows = av1_tier3 ? align_up_u32((height + 1u) / 2u, 8u) : (height + 1u) / 2u;
    const uint64_t min_luma = (uint64_t)dt_y_pitch * dt_y_rows * sample_bytes;
    const uint64_t min_chroma = (uint64_t)dt_uv_pitch * 2ull * dt_uv_rows * sample_bytes;
    if (dt_y_pitch < width || dt_y_pitch > 65536u ||
        dt_uv_pitch < (width + 1u) / 2u || dt_uv_pitch > 32768u ||
        dst_chroma_off < min_luma || dst_chroma_off > imp_target_bytes ||
        min_chroma > imp_target_bytes - dst_chroma_off)
        return false;
    if (av1_tier3 && ((dt_y_pitch % 16u) != 0u || (dt_uv_pitch % (16u / sample_bytes)) != 0u))
        return false;

    out_surf->db_y_pitch = session->dpb_y_pitch;
    out_surf->db_uv_pitch = session->dpb_uv_pitch;
    out_surf->db_aligned_height = session->dpb_aligned_h;
    out_surf->db_luma_bytes = session->dpb_luma_bytes;
    out_surf->db_chroma_bytes = session->dpb_chroma_bytes;
    out_surf->dt_y_pitch = dt_y_pitch;
    out_surf->dt_uv_pitch = dt_uv_pitch;
    out_surf->dt_chroma_offset = (uint32_t)dst_chroma_off;
    out_surf->dt_target_bytes = (uint32_t)imp_target_bytes;
    return true;
}

static bool h26x_check_idr_resize(enum garnet_vcn5_codec codec,
                                  const struct garnet_vcn5_decode_job *job,
                                  uint32_t req_w, uint32_t req_h,
                                  uint32_t *out_coded_w, uint32_t *out_coded_h) {
    if (!job || !out_coded_w || !out_coded_h) return false;
    *out_coded_w = 0u;
    *out_coded_h = 0u;

    uint8_t *tmp = (uint8_t *)malloc(job->bitstream_bytes + 4096u);
    if (!tmp) return false;
    uint32_t slice_offsets[GARNET_VCN5_MAX_SLICES];
    uint32_t slice_count = 0u;
    size_t annex_b_bytes = 0u;
    bool ok = false;

    if (job->nal_length_size == 0u && job->slice_offsets && job->slice_count > 0u &&
        job->slice_count <= GARNET_VCN5_MAX_SLICES) {
        memcpy(tmp, job->bitstream, job->bitstream_bytes);
        annex_b_bytes = job->bitstream_bytes;
        memcpy(slice_offsets, job->slice_offsets, job->slice_count * sizeof(uint32_t));
        slice_count = job->slice_count;
        ok = true;
    } else {
        ok = garnet_vcn5_h26x_prepare_bitstream(
            codec, job->bitstream, job->bitstream_bytes, job->nal_length_size,
            tmp, job->bitstream_bytes + 4096u, &annex_b_bytes,
            slice_offsets, GARNET_VCN5_MAX_SLICES, &slice_count);
    }

    if (ok && codec == GARNET_VCN5_CODEC_H264) {
        struct garnet_vt_h264_native_plan plan;
        if (garnet_vt_h264_plan_frame(job->h264_params, tmp, annex_b_bytes,
                                      slice_offsets, slice_count, job->h264_dpb, &plan) == VK_SUCCESS &&
            plan.sps && plan.reset) {
            const uint32_t cw = (plan.sps->pic_width_in_mbs_minus1 + 1u) * 16u;
            const uint32_t ch = (plan.sps->pic_height_in_map_units_minus1 + 1u) * 16u;
            if (req_w <= cw && req_h <= ch) {
                *out_coded_w = cw;
                *out_coded_h = ch;
                free(tmp);
                return true;
            }
        }
    } else if (ok && codec == GARNET_VCN5_CODEC_HEVC) {
        struct garnet_vt_h265_native_plan plan;
        if (garnet_vt_h265_plan_frame(job->h265_params, tmp, annex_b_bytes,
                                      slice_offsets, slice_count, job->h265_dpb, &plan) == VK_SUCCESS &&
            plan.sps && plan.reset) {
            const uint32_t cw = plan.sps->pic_width_in_luma_samples;
            const uint32_t ch = plan.sps->pic_height_in_luma_samples;
            if (req_w <= cw && req_h <= ch) {
                *out_coded_w = cw;
                *out_coded_h = ch;
                free(tmp);
                return true;
            }
        }
    }
    free(tmp);
    return false;
}

enum garnet_vcn5_status garnet_vcn5_session_submit_decode(struct garnet_vcn5_session *session,
                                                          const struct garnet_vcn5_decode_job *job,
                                                          uint64_t *out_fence) {
    if (out_fence) *out_fence = 0ull;
    if (!session || !job || !job->bitstream || job->bitstream_bytes == 0u ||
        job->bitstream_bytes > GARNET_VCN5_MAX_BITSTREAM_BYTES || !out_fence ||
        session->profile.direction != GARNET_VCN5_DIR_DECODE) {
        if (job && job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
        return GARNET_VCN5_ERR_INVALID_ARG;
    }

    /* Fail closed if real codec parameters or DPB state were not supplied (zero stubs!). */
    if (session->profile.codec == GARNET_VCN5_CODEC_H264 && (!job->h264_params || !job->h264_dpb)) {
        if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
        return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
    }
    if (session->profile.codec == GARNET_VCN5_CODEC_HEVC && (!job->h265_params || !job->h265_dpb)) {
        if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
        return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
    }
    if (session->profile.codec == GARNET_VCN5_CODEC_AV1 && (!job->av1_params || !job->av1_dpb)) {
        if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
        return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
    }

    uint32_t w = job->width ? job->width : session->profile.width;
    uint32_t h = job->height ? job->height : session->profile.height;
    const uint32_t sample_bytes = session->profile.bit_depth >= 10u ? 2u : 1u;

    /* For AV1, plan the full temporal unit upfront so hidden frames, show_existing_frame,
     * and in-band OBU_SEQUENCE_HEADER dynamic resolution changes are handled cleanly. */
    struct garnet_vt_av1_native_plan av1_plans[8];
    uint32_t av1_plan_count = 0u;
    struct garnet_vt_av1_parameters av1_updated_params;
    if (session->profile.codec == GARNET_VCN5_CODEC_AV1) {
        VkExtent2D plan_extent = { session->profile.width, session->profile.height };
        if (garnet_vt_av1_plan_tu(job->av1_params, job->bitstream, job->bitstream_bytes,
                                  plan_extent, job->av1_dpb,
                                  av1_plans, 8u, &av1_plan_count, &av1_updated_params) != VK_SUCCESS ||
            av1_plan_count == 0u) {
            if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
            return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
        }
        if (av1_plans[0].requiresSessionResize &&
            (av1_plans[0].sequenceWidth > session->profile.width ||
             av1_plans[0].sequenceHeight > session->profile.height)) {
            enum garnet_vcn5_status rst = session_resize_decode(
                session, av1_plans[0].sequenceWidth, av1_plans[0].sequenceHeight, job->timeout_ns);
            if (rst != GARNET_VCN5_OK) {
                if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                return rst;
            }
        }
        if (w > session->profile.width || h > session->profile.height) {
            if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
            return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
        }
    } else if (w > session->profile.width || h > session->profile.height) {
        /* Dynamic mid-stream upsize for H.264/HEVC requires a matching SPS & IDR reset. */
        uint32_t coded_w = 0u, coded_h = 0u;
        if (!h26x_check_idr_resize(session->profile.codec, job, w, h, &coded_w, &coded_h)) {
            if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
            return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
        }
        const uint32_t resize_w = (coded_w > w) ? coded_w : w;
        const uint32_t resize_h = (coded_h > h) ? coded_h : h;
        enum garnet_vcn5_status rst = session_resize_decode(session, resize_w, resize_h, job->timeout_ns);
        if (rst != GARNET_VCN5_OK) {
            if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
            return rst;
        }
    }

    /* Validate destination output layout (CPU output_buf and/or zero-copy host surface). */
    struct garnet_vt_layout output = {0};
    const bool has_host_zc_desc = (job->zero_copy_host_base != NULL && job->zero_copy_host_bytes > 0u);
    if (job->output_buf != NULL || has_host_zc_desc) {
        const uint64_t y_stride = job->y_pitch ? (uint64_t)job->y_pitch * sample_bytes : (uint64_t)w * sample_bytes;
        const uint64_t dst_y = job->output_y_pitch ? (uint64_t)job->output_y_pitch : y_stride;
        const uint64_t uv_stride = job->uv_pitch ? (uint64_t)job->uv_pitch * 2ull * sample_bytes : dst_y;
        const uint64_t dst_uv = job->output_uv_pitch ? (uint64_t)job->output_uv_pitch : uv_stride;
        const size_t avail_bytes = job->output_buf != NULL
            ? job->output_buf_bytes
            : (job->zero_copy_plane0_offset <= job->zero_copy_host_bytes
                   ? (job->zero_copy_host_bytes - job->zero_copy_plane0_offset)
                   : 0u);
        output = (struct garnet_vt_layout){
            .format = sample_bytes == 2u ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16
                                         : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
            .width = w, .height = h, .bytes = avail_bytes,
            .pitch = {(uint32_t)dst_y, (uint32_t)dst_uv},
        };
        output.offset[1] = job->output_chroma_offset ? job->output_chroma_offset : job->chroma_offset;
        if (!output.offset[1]) output.offset[1] = dst_y * h;
        struct garnet_vt_plane planes[2];
        if (dst_y > UINT32_MAX || dst_uv > UINT32_MAX || garnet_vt_planes(&output, planes) != 2) {
            if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
            return GARNET_VCN5_ERR_INVALID_ARG;
        }
    }

    /* AV1 show_existing_frame / multi-frame TU (or overwriting a slot with pending readback)
     * requires prior queued frames to finish updating/reading DPB & linear shadow slots. */
    if (session->profile.codec == GARNET_VCN5_CODEC_AV1) {
        bool need_flush = (av1_plan_count > 1u || av1_plans[av1_plan_count - 1u].showExisting);
        if (!need_flush && av1_plans[av1_plan_count - 1u].standard.refresh_frame_flags != 0u) {
            const int8_t target_slot = (int8_t)av1_plans[av1_plan_count - 1u].setupSlot;
            pthread_mutex_lock(&session->lock);
            for (uint32_t i = 0u; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
                if (session->slots[i].in_use && session->slots[i].readback_slot == target_slot) {
                    need_flush = true;
                    break;
                }
            }
            pthread_mutex_unlock(&session->lock);
        }
        if (need_flush) {
            enum garnet_vcn5_status fst = garnet_vcn5_session_flush(session, job->timeout_ns);
            if (fst != GARNET_VCN5_OK) {
                if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                return fst;
            }
        }
    }

    const int slot_idx = acquire_session_slot(session, job->timeout_ns);
    if (slot_idx < 0) {
        if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
        return session->poisoned ? GARNET_VCN5_ERR_POISONED : GARNET_VCN5_ERR_BUSY;
    }

    pthread_mutex_lock(&session->lock);
    struct garnet_vcn5_session_slot *s = &session->slots[slot_idx];
    if (session->poisoned || session->closing) {
        s->reserved = false;
        pthread_mutex_unlock(&session->lock);
        if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
        return GARNET_VCN5_ERR_POISONED;
    }

    /* Fixed session DPB geometry (preserved across downsize/RPR; reallocated on upsize). */
    const uint32_t dpb_y_pitch = session->dpb_y_pitch;
    const uint32_t dpb_uv_pitch = session->dpb_uv_pitch;
    const uint32_t dpb_chroma_off = session->dpb_luma_bytes;
    const uint32_t dpb_target_bytes = session->dpb_slot_bytes;
    if (session->dpb_slot_count == 0u || dpb_target_bytes == 0u ||
        dpb_target_bytes > session->dpb_slot_bos[0].size) {
        s->reserved = false;
        pthread_mutex_unlock(&session->lock);
        if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
        return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
    }

    const struct garnet_vcn5_dec_surface_desc staging_surf = {
        .db_y_pitch = session->dpb_y_pitch,
        .db_uv_pitch = session->dpb_uv_pitch,
        .db_aligned_height = session->dpb_aligned_h,
        .db_luma_bytes = session->dpb_luma_bytes,
        .db_chroma_bytes = session->dpb_chroma_bytes,
        .dt_y_pitch = dpb_y_pitch,
        .dt_uv_pitch = dpb_uv_pitch,
        .dt_chroma_offset = dpb_chroma_off,
        .dt_target_bytes = dpb_target_bytes,
    };

    /* Attempt zero-CPU host-page import of the destination surface (4 KiB size-rounded like
     * garnet_vt_import.c so 4K NV12 0xBDD800 rounds cleanly to 0xBDE000; fail-closed fallback). */
    struct garnet_vcn5_bo imported_bo;
    memset(&imported_bo, 0, sizeof(imported_bo));
    size_t imported_plane0_off = 0u;
    size_t imported_usable_bytes = 0u;
    if (garnet_vcn5_zero_copy_enabled() && session->client->transport.bo_import_host != NULL) {
        const void *zc_base = has_host_zc_desc ? job->zero_copy_host_base : job->output_buf;
        const size_t zc_bytes = has_host_zc_desc ? job->zero_copy_host_bytes : job->output_buf_bytes;
        const size_t zc_p0 = has_host_zc_desc ? job->zero_copy_plane0_offset : 0u;
        const uintptr_t host_va = (uintptr_t)zc_base;
        const uint64_t import_bytes = garnet_vt_import_size((uint64_t)zc_bytes, GARNET_VCN5_PAGE_ALIGN);
        if (zc_base != NULL && zc_bytes > 0u && zc_p0 <= zc_bytes &&
            (host_va & (GARNET_VCN5_PAGE_ALIGN - 1ull)) == 0ull &&
            import_bytes > 0ull && import_bytes <= (uint64_t)RDNA4N_IMPORT_MAX_BO &&
            host_va <= UINTPTR_MAX - import_bytes) {
            if (garnet_vcn5_bo_import_host(session->client, (uint64_t)host_va, import_bytes,
                                           RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE,
                                           &imported_bo) == GARNET_VCN5_OK) {
                imported_plane0_off = zc_p0;
                imported_usable_bytes = zc_bytes - zc_p0;
            }
        }
    }

    /* Handle AV1 standalone or trailing show_existing_frame (output directly from linear slot!). */
    if (session->profile.codec == GARNET_VCN5_CODEC_AV1 &&
        av1_plans[av1_plan_count - 1u].showExisting) {
        /* If hidden frames precede show_existing_frame in the same TU, decode them first. */
        if (av1_plan_count > 1u) {
            const uint64_t bs_alloc = align_up_u64((uint64_t)job->bitstream_bytes + 4096ull, GARNET_VCN5_PAGE_ALIGN);
            const uint64_t tgt_alloc = align_up_u64(dpb_target_bytes, GARNET_VCN5_PAGE_ALIGN);
            enum garnet_vcn5_status hst = ensure_pooled_bo_flags(
                session->client, &s->ib_bo, GARNET_VCN5_SLOT_IB_BYTES, GARNET_VCN5_PAGE_ALIGN,
                RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE | RDNA4N_VM_PAGE_EXECUTABLE);
            if (hst == GARNET_VCN5_OK)
                hst = ensure_pooled_bo(session->client, &s->msg_bo, GARNET_VCN5_SLOT_MSG_BYTES, GARNET_VCN5_PAGE_ALIGN);
            if (hst == GARNET_VCN5_OK)
                hst = ensure_pooled_bo(session->client, &s->table_bo, GARNET_VCN5_SLOT_TABLE_BYTES, GARNET_VCN5_PAGE_ALIGN);
            if (hst == GARNET_VCN5_OK)
                hst = ensure_pooled_bo(session->client, &s->bs_bo, bs_alloc, GARNET_VCN5_PAGE_ALIGN);
            if (hst == GARNET_VCN5_OK)
                hst = ensure_pooled_bo(session->client, &s->target_bo, tgt_alloc, GARNET_VCN5_PAGE_ALIGN);
            if (hst != GARNET_VCN5_OK) {
                garnet_vcn5_bo_free(session->client, &imported_bo);
                s->reserved = false;
                pthread_mutex_unlock(&session->lock);
                if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                return hst;
            }
            memcpy(s->bs_bo.cpu_ptr, job->bitstream, job->bitstream_bytes);
            if (job->bitstream_bytes < s->bs_bo.size) {
                size_t pad = (size_t)s->bs_bo.size - job->bitstream_bytes;
                if (pad > 256u) pad = 256u;
                memset((uint8_t *)s->bs_bo.cpu_ptr + job->bitstream_bytes, 0, pad);
            }
            uint64_t dpb_vas[9];
            for (uint32_t i = 0; i < 9u; ++i) dpb_vas[i] = session->dpb_slot_bos[i].gpu_va;
            const bool use_t3 = job->av1_tier3 || vcn5_av1_tier3_env_enabled();
            for (uint32_t k = 0u; k + 1u < av1_plan_count; ++k) {
                if (av1_plans[k].showExisting) continue;
                uint32_t hid_ib_dw = 0u;
                const bool hid_refreshes = (av1_plans[k].standard.refresh_frame_flags != 0u);
                if (hid_refreshes && !use_t3) {
                    hst = ensure_av1_linear_slot_bo_locked(session, av1_plans[k].setupSlot);
                    if (hst != GARNET_VCN5_OK) {
                        garnet_vcn5_bo_free(session->client, &imported_bo);
                        s->reserved = false;
                        pthread_mutex_unlock(&session->lock);
                        if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                        return hst;
                    }
                }
                const uint64_t hid_tgt_va = hid_refreshes
                    ? (use_t3 ? dpb_vas[av1_plans[k].setupSlot]
                              : session->av1_linear_slot_bos[av1_plans[k].setupSlot].gpu_va)
                    : s->target_bo.gpu_va;
                if (!garnet_vcn5_build_av1_dec_payload_from_plan(
                        &av1_plans[k], job->bitstream_bytes, session->session_handle,
                        session->profile.bit_depth, use_t3, &staging_surf,
                        s->msg_bo.gpu_va, hid_tgt_va, session->session_ctx_bo.gpu_va,
                        s->bs_bo.gpu_va, session->session_ctx_bo.gpu_va + GARNET_VCN5_SESSION_CTX_BYTES,
                        session->codec_ctx_bytes, s->table_bo.gpu_va, dpb_vas,
                        (uint32_t *)s->ib_bo.cpu_ptr, (uint32_t)(s->ib_bo.size / 4ull), &hid_ib_dw,
                        (uint8_t *)s->msg_bo.cpu_ptr, (size_t)s->msg_bo.size,
                        (uint8_t *)s->table_bo.cpu_ptr, (size_t)s->table_bo.size)) {
                    garnet_vcn5_bo_free(session->client, &imported_bo);
                    s->reserved = false;
                    pthread_mutex_unlock(&session->lock);
                    if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                    return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
                }
                uint64_t hid_job = 0ull;
                hst = session_submit_ib_retry_busy(session, &s->ib_bo, hid_ib_dw, job->timeout_ns,
                                                   true, false, &hid_job);
                if (hst == GARNET_VCN5_OK) {
                    bool hdone = false;
                    const uint64_t htmo = job->timeout_ns ? job->timeout_ns : GARNET_VCN5_DEFAULT_TIMEOUT_NS;
                    hst = garnet_vcn5_client_wait_job(session->client, hid_job, htmo, &hdone);
                }
                if (hst != GARNET_VCN5_OK) {
                    if (hst == GARNET_VCN5_ERR_TIMEOUT || hst == GARNET_VCN5_ERR_WAIT) {
                        session->poisoned = true;
                        session->wedged = true;
                        garnet_vcn5_bo_quarantine(session->client, &imported_bo);
                    } else {
                        garnet_vcn5_bo_free(session->client, &imported_bo);
                    }
                    s->reserved = false;
                    pthread_mutex_unlock(&session->lock);
                    if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                    return hst;
                }
                if (hid_refreshes && av1_plans[k].setupSlot < 9u) {
                    session->av1_slot_linear_in_dpb[av1_plans[k].setupSlot] = use_t3;
                }
            }
        }

        const struct garnet_vt_av1_native_plan *show_plan = &av1_plans[av1_plan_count - 1u];
        const uint32_t src_slot = show_plan->showExistingSlot;
        enum garnet_vcn5_status show_st = GARNET_VCN5_OK;
        bool quarantine_imp = false;
        const bool wants_output = (job->output_buf != NULL || job->copy_output_cb != NULL || has_host_zc_desc);

        if (wants_output) {
            const struct garnet_vcn5_bo *src_bo =
                (src_slot < session->dpb_slot_count && src_slot < 9u)
                    ? (session->av1_slot_linear_in_dpb[src_slot]
                           ? &session->dpb_slot_bos[src_slot]
                           : &session->av1_linear_slot_bos[src_slot])
                    : NULL;
            if (!src_bo || !src_bo->active) {
                show_st = GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
            } else if (imported_bo.active && client_supports_sdma_copy(session->client)) {
                const uint32_t src_y_stride = dpb_y_pitch * sample_bytes;
                const uint32_t src_uv_stride = dpb_uv_pitch * 2u * sample_bytes;
                show_st = session_exec_sdma_copy_locked(
                    session, s,
                    src_bo->gpu_va, src_y_stride, src_uv_stride, dpb_chroma_off,
                    imported_bo.gpu_va + imported_plane0_off, output.pitch[0], output.pitch[1],
                    (size_t)output.offset[1], w, h, sample_bytes, job->timeout_ns);
                if (show_st == GARNET_VCN5_OK) {
                    session->total_zero_copy_sdma++;
                } else if (show_st == GARNET_VCN5_ERR_TIMEOUT || show_st == GARNET_VCN5_ERR_WAIT) {
                    quarantine_imp = true;
                    session->poisoned = true;
                    session->wedged = true;
                    garnet_vcn5_bo_quarantine(session->client, &s->sdma_ib_bo);
                } else if (src_bo->cpu_ptr != NULL &&
                           (job->output_buf != NULL || job->copy_output_cb != NULL) &&
                           copy_decode_output_cpu((const uint8_t *)src_bo->cpu_ptr,
                                                  w, h, dpb_y_pitch, dpb_uv_pitch, dpb_chroma_off,
                                                  session->profile.bit_depth,
                                                  job->output_buf, output.pitch[0], output.pitch[1],
                                                  (size_t)output.offset[1],
                                                  job->copy_output_cb, job->copy_output_ctx)) {
                    session->total_cpu_copy_fallbacks++;
                    show_st = GARNET_VCN5_OK;
                }
            } else if (job->output_buf != NULL || job->copy_output_cb != NULL) {
                /* Staged linear readback: copies directly if CPU-mapped, or via SDMA -> target_bo -> CPU
                 * when src_bo is in VRAM (cpu_ptr == NULL, e.g. GARNET_VCN_ZERO_COPY=0 or import fail). */
                show_st = copy_gpu_linear_slot_to_cpu_locked(
                    session, s, src_bo, w, h, dpb_y_pitch, dpb_uv_pitch, dpb_chroma_off,
                    session->profile.bit_depth, job->output_buf, output.pitch[0], output.pitch[1],
                    (size_t)output.offset[1], job->copy_output_cb, job->copy_output_ctx, job->timeout_ns);
            } else {
                show_st = GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
            }
        }

        if (imported_bo.active) {
            if (quarantine_imp) garnet_vcn5_bo_quarantine(session->client, &imported_bo);
            else garnet_vcn5_bo_free(session->client, &imported_bo);
        }
        s->reserved = false;
        if (show_st == GARNET_VCN5_OK) {
            *job->av1_dpb = show_plan->nextDpb;
            const uint64_t fence = session->next_fence++;
            record_retired_locked(session, fence, GARNET_VCN5_OK, 0u);
            *out_fence = fence;
        }
        pthread_mutex_unlock(&session->lock);
        if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
        return show_st;
    }

    const uint64_t bs_alloc = align_up_u64((uint64_t)job->bitstream_bytes + 4096ull, GARNET_VCN5_PAGE_ALIGN);
    const uint64_t tgt_alloc = align_up_u64(dpb_target_bytes, GARNET_VCN5_PAGE_ALIGN);

    enum garnet_vcn5_status st = ensure_pooled_bo_flags(
        session->client, &s->ib_bo, GARNET_VCN5_SLOT_IB_BYTES, GARNET_VCN5_PAGE_ALIGN,
        RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE | RDNA4N_VM_PAGE_EXECUTABLE);
    if (st == GARNET_VCN5_OK)
        st = ensure_pooled_bo(session->client, &s->msg_bo, GARNET_VCN5_SLOT_MSG_BYTES, GARNET_VCN5_PAGE_ALIGN);
    if (st == GARNET_VCN5_OK)
        st = ensure_pooled_bo(session->client, &s->table_bo, GARNET_VCN5_SLOT_TABLE_BYTES, GARNET_VCN5_PAGE_ALIGN);
    if (st == GARNET_VCN5_OK)
        st = ensure_pooled_bo(session->client, &s->bs_bo, bs_alloc, GARNET_VCN5_PAGE_ALIGN);
    if (st != GARNET_VCN5_OK) {
        garnet_vcn5_bo_free(session->client, &imported_bo);
        s->reserved = false;
        pthread_mutex_unlock(&session->lock);
        if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
        return st;
    }

    uint64_t dpb_vas[17];
    memset(dpb_vas, 0, sizeof(dpb_vas));
    for (uint32_t i = 0; i < session->dpb_slot_count && i < 17u; ++i)
        dpb_vas[i] = session->dpb_slot_bos[i].gpu_va;

    const bool use_av1_tier3 = (session->profile.codec == GARNET_VCN5_CODEC_AV1) &&
                               (job->av1_tier3 || vcn5_av1_tier3_env_enabled());
    enum garnet_vcn5_zc_mode zc_mode = GARNET_VCN5_ZC_NONE;
    struct garnet_vcn5_dec_surface_desc direct_surf;
    bool try_direct = false;
    if (imported_bo.active) {
        try_direct = compute_direct_dt_surface(
            session, imported_bo.gpu_va + imported_plane0_off, imported_usable_bytes,
            w, h, sample_bytes, output.pitch[0], output.pitch[1], (size_t)output.offset[1],
            use_av1_tier3, &direct_surf);
        if (try_direct) {
            zc_mode = GARNET_VCN5_ZC_DIRECT;
        } else if (client_supports_sdma_copy(session->client)) {
            zc_mode = GARNET_VCN5_ZC_SDMA;
        } else {
            garnet_vcn5_bo_free(session->client, &imported_bo);
        }
    }

    uint32_t ib_dw = 0u;
    bool built = false;
    uint64_t sdma_src_va = 0ull;
    bool show_output = true;
    int8_t readback_slot = -1;
    bool readback_from_dpb = false;
    struct garnet_vt_h264_dpb next_h264_dpb;
    struct garnet_vt_h265_dpb next_h265_dpb;
    struct garnet_vt_av1_dpb next_av1_dpb;

    if (session->profile.codec == GARNET_VCN5_CODEC_H264 ||
        session->profile.codec == GARNET_VCN5_CODEC_HEVC) {
        uint32_t slice_offsets[GARNET_VCN5_MAX_SLICES];
        uint32_t slice_count = 0u;
        size_t annex_b_bytes = 0u;
        const uint8_t *annex_b_ptr = (const uint8_t *)s->bs_bo.cpu_ptr;

        if (job->nal_length_size == 0u && job->slice_offsets && job->slice_count > 0u &&
            job->slice_count <= GARNET_VCN5_MAX_SLICES) {
            memcpy(s->bs_bo.cpu_ptr, job->bitstream, job->bitstream_bytes);
            annex_b_bytes = job->bitstream_bytes;
            memcpy(slice_offsets, job->slice_offsets, job->slice_count * sizeof(uint32_t));
            slice_count = job->slice_count;
        } else {
            if (!garnet_vcn5_h26x_prepare_bitstream(session->profile.codec,
                                                    job->bitstream, job->bitstream_bytes,
                                                    job->nal_length_size,
                                                    (uint8_t *)s->bs_bo.cpu_ptr,
                                                    (size_t)s->bs_bo.size, &annex_b_bytes,
                                                    slice_offsets, GARNET_VCN5_MAX_SLICES,
                                                    &slice_count)) {
                garnet_vcn5_bo_free(session->client, &imported_bo);
                s->reserved = false;
                pthread_mutex_unlock(&session->lock);
                if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                return GARNET_VCN5_ERR_INVALID_IB;
            }
        }
        /* Zero-pad tail of bitstream BO cleanly */
        if (annex_b_bytes < s->bs_bo.size) {
            size_t pad = (size_t)s->bs_bo.size - annex_b_bytes;
            if (pad > 256u) pad = 256u;
            memset((uint8_t *)s->bs_bo.cpu_ptr + annex_b_bytes, 0, pad);
        }

        if (zc_mode == GARNET_VCN5_ZC_DIRECT) {
            const uint64_t imp_va = imported_bo.gpu_va + imported_plane0_off;
            if (session->profile.codec == GARNET_VCN5_CODEC_H264) {
                built = garnet_vcn5_build_h264_dec_payload_ex(
                    job->h264_params, job->h264_dpb,
                    annex_b_ptr, annex_b_bytes, slice_offsets, slice_count,
                    session->session_handle, &direct_surf,
                    s->msg_bo.gpu_va, imp_va,
                    session->session_ctx_bo.gpu_va, s->bs_bo.gpu_va,
                    session->session_ctx_bo.gpu_va + GARNET_VCN5_SESSION_CTX_BYTES,
                    session->codec_ctx_bytes, s->table_bo.gpu_va, dpb_vas,
                    (uint32_t *)s->ib_bo.cpu_ptr, (uint32_t)(s->ib_bo.size / 4ull), &ib_dw,
                    (uint8_t *)s->msg_bo.cpu_ptr, (size_t)s->msg_bo.size,
                    (uint8_t *)s->table_bo.cpu_ptr, (size_t)s->table_bo.size,
                    &next_h264_dpb);
            } else {
                built = garnet_vcn5_build_hevc_dec_payload_ex(
                    job->h265_params, job->h265_dpb,
                    annex_b_ptr, annex_b_bytes, slice_offsets, slice_count,
                    session->session_handle, session->profile.bit_depth, &direct_surf,
                    s->msg_bo.gpu_va, imp_va,
                    session->session_ctx_bo.gpu_va, s->bs_bo.gpu_va,
                    session->session_ctx_bo.gpu_va + GARNET_VCN5_SESSION_CTX_BYTES,
                    session->codec_ctx_bytes, s->table_bo.gpu_va, dpb_vas,
                    (uint32_t *)s->ib_bo.cpu_ptr, (uint32_t)(s->ib_bo.size / 4ull), &ib_dw,
                    (uint8_t *)s->msg_bo.cpu_ptr, (size_t)s->msg_bo.size,
                    (uint8_t *)s->table_bo.cpu_ptr, (size_t)s->table_bo.size,
                    &next_h265_dpb);
            }
            if (!built) {
                /* Coded height (e.g. 1088) exceeded visible IOSurface chroma offset (e.g. 1080):
                 * downgrade cleanly to SDMA zero-CPU copy or CPU row-copy! */
                if (client_supports_sdma_copy(session->client)) {
                    zc_mode = GARNET_VCN5_ZC_SDMA;
                } else {
                    garnet_vcn5_bo_free(session->client, &imported_bo);
                    zc_mode = GARNET_VCN5_ZC_NONE;
                }
            }
        }

        if (!built) {
            st = ensure_pooled_bo(session->client, &s->target_bo, tgt_alloc, GARNET_VCN5_PAGE_ALIGN);
            if (st != GARNET_VCN5_OK) {
                garnet_vcn5_bo_free(session->client, &imported_bo);
                s->reserved = false;
                pthread_mutex_unlock(&session->lock);
                if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                return st;
            }
            sdma_src_va = s->target_bo.gpu_va;
            if (session->profile.codec == GARNET_VCN5_CODEC_H264) {
                built = garnet_vcn5_build_h264_dec_payload_ex(
                    job->h264_params, job->h264_dpb,
                    annex_b_ptr, annex_b_bytes, slice_offsets, slice_count,
                    session->session_handle, &staging_surf,
                    s->msg_bo.gpu_va, s->target_bo.gpu_va,
                    session->session_ctx_bo.gpu_va, s->bs_bo.gpu_va,
                    session->session_ctx_bo.gpu_va + GARNET_VCN5_SESSION_CTX_BYTES,
                    session->codec_ctx_bytes, s->table_bo.gpu_va, dpb_vas,
                    (uint32_t *)s->ib_bo.cpu_ptr, (uint32_t)(s->ib_bo.size / 4ull), &ib_dw,
                    (uint8_t *)s->msg_bo.cpu_ptr, (size_t)s->msg_bo.size,
                    (uint8_t *)s->table_bo.cpu_ptr, (size_t)s->table_bo.size,
                    &next_h264_dpb);
            } else {
                built = garnet_vcn5_build_hevc_dec_payload_ex(
                    job->h265_params, job->h265_dpb,
                    annex_b_ptr, annex_b_bytes, slice_offsets, slice_count,
                    session->session_handle, session->profile.bit_depth, &staging_surf,
                    s->msg_bo.gpu_va, s->target_bo.gpu_va,
                    session->session_ctx_bo.gpu_va, s->bs_bo.gpu_va,
                    session->session_ctx_bo.gpu_va + GARNET_VCN5_SESSION_CTX_BYTES,
                    session->codec_ctx_bytes, s->table_bo.gpu_va, dpb_vas,
                    (uint32_t *)s->ib_bo.cpu_ptr, (uint32_t)(s->ib_bo.size / 4ull), &ib_dw,
                    (uint8_t *)s->msg_bo.cpu_ptr, (size_t)s->msg_bo.size,
                    (uint8_t *)s->table_bo.cpu_ptr, (size_t)s->table_bo.size,
                    &next_h265_dpb);
            }
        }
    } else if (session->profile.codec == GARNET_VCN5_CODEC_AV1) {
        memcpy(s->bs_bo.cpu_ptr, job->bitstream, job->bitstream_bytes);
        if (job->bitstream_bytes < s->bs_bo.size) {
            size_t pad = (size_t)s->bs_bo.size - job->bitstream_bytes;
            if (pad > 256u) pad = 256u;
            memset((uint8_t *)s->bs_bo.cpu_ptr + job->bitstream_bytes, 0, pad);
        }

        /* Decode any hidden frames preceding the final frame in a multi-frame TU. */
        if (av1_plan_count > 1u) {
            st = ensure_pooled_bo(session->client, &s->target_bo, tgt_alloc, GARNET_VCN5_PAGE_ALIGN);
            if (st != GARNET_VCN5_OK) {
                garnet_vcn5_bo_free(session->client, &imported_bo);
                s->reserved = false;
                pthread_mutex_unlock(&session->lock);
                if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                return st;
            }
            for (uint32_t k = 0u; k + 1u < av1_plan_count; ++k) {
                if (av1_plans[k].showExisting) continue;
                uint32_t hid_dw = 0u;
                const bool hid_refreshes = (av1_plans[k].standard.refresh_frame_flags != 0u);
                if (hid_refreshes && !use_av1_tier3) {
                    st = ensure_av1_linear_slot_bo_locked(session, av1_plans[k].setupSlot);
                    if (st != GARNET_VCN5_OK) {
                        garnet_vcn5_bo_free(session->client, &imported_bo);
                        s->reserved = false;
                        pthread_mutex_unlock(&session->lock);
                        if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                        return st;
                    }
                }
                const uint64_t hid_tgt_va = hid_refreshes
                    ? (use_av1_tier3 ? dpb_vas[av1_plans[k].setupSlot]
                                     : session->av1_linear_slot_bos[av1_plans[k].setupSlot].gpu_va)
                    : s->target_bo.gpu_va;
                if (!garnet_vcn5_build_av1_dec_payload_from_plan(
                        &av1_plans[k], job->bitstream_bytes, session->session_handle,
                        session->profile.bit_depth, use_av1_tier3, &staging_surf,
                        s->msg_bo.gpu_va, hid_tgt_va, session->session_ctx_bo.gpu_va,
                        s->bs_bo.gpu_va, session->session_ctx_bo.gpu_va + GARNET_VCN5_SESSION_CTX_BYTES,
                        session->codec_ctx_bytes, s->table_bo.gpu_va, dpb_vas,
                        (uint32_t *)s->ib_bo.cpu_ptr, (uint32_t)(s->ib_bo.size / 4ull), &hid_dw,
                        (uint8_t *)s->msg_bo.cpu_ptr, (size_t)s->msg_bo.size,
                        (uint8_t *)s->table_bo.cpu_ptr, (size_t)s->table_bo.size)) {
                    garnet_vcn5_bo_free(session->client, &imported_bo);
                    s->reserved = false;
                    pthread_mutex_unlock(&session->lock);
                    if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                    return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
                }
                uint64_t hid_job = 0ull;
                st = session_submit_ib_retry_busy(session, &s->ib_bo, hid_dw, job->timeout_ns,
                                                  true, false, &hid_job);
                if (st == GARNET_VCN5_OK) {
                    bool hdone = false;
                    const uint64_t htmo = job->timeout_ns ? job->timeout_ns : GARNET_VCN5_DEFAULT_TIMEOUT_NS;
                    st = garnet_vcn5_client_wait_job(session->client, hid_job, htmo, &hdone);
                }
                if (st != GARNET_VCN5_OK) {
                    if (st == GARNET_VCN5_ERR_TIMEOUT || st == GARNET_VCN5_ERR_WAIT) {
                        session->poisoned = true;
                        session->wedged = true;
                        garnet_vcn5_bo_quarantine(session->client, &imported_bo);
                    } else {
                        garnet_vcn5_bo_free(session->client, &imported_bo);
                    }
                    s->reserved = false;
                    pthread_mutex_unlock(&session->lock);
                    if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                    return st;
                }
                if (hid_refreshes && av1_plans[k].setupSlot < 9u) {
                    session->av1_slot_linear_in_dpb[av1_plans[k].setupSlot] = use_av1_tier3;
                }
            }
        }

        const struct garnet_vt_av1_native_plan *final_plan = &av1_plans[av1_plan_count - 1u];
        next_av1_dpb = final_plan->nextDpb;
        const bool av1_refreshes = (final_plan->standard.refresh_frame_flags != 0u);
        show_output = final_plan->showFrame;

        if (!show_output && imported_bo.active) {
            garnet_vcn5_bo_free(session->client, &imported_bo);
            zc_mode = GARNET_VCN5_ZC_NONE;
        }

        /* Any reference-refreshing AV1 frame MUST decode into its persistent slot BO:
         *  - Tier-3 (UNIFIED_DT): directly into dpb_vas[setupSlot] (omitting setupSlot from reflist
         *    across ZC_DIRECT, ZC_SDMA, and ZC_NONE — firmware never dual-writes a separate DPB slot!)
         *  - Tier-2: linear DT into av1_linear_slot_bos[setupSlot] alongside 256B_2D DPB so later
         *    show_existing_frame copies clean untiled pixels! */
        if (av1_refreshes) {
            if (!use_av1_tier3) {
                st = ensure_av1_linear_slot_bo_locked(session, final_plan->setupSlot);
                if (st != GARNET_VCN5_OK) {
                    garnet_vcn5_bo_free(session->client, &imported_bo);
                    s->reserved = false;
                    pthread_mutex_unlock(&session->lock);
                    if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                    return st;
                }
            }
            if (zc_mode == GARNET_VCN5_ZC_DIRECT) {
                if (client_supports_sdma_copy(session->client)) {
                    zc_mode = GARNET_VCN5_ZC_SDMA;
                } else {
                    garnet_vcn5_bo_free(session->client, &imported_bo);
                    zc_mode = GARNET_VCN5_ZC_NONE;
                }
            }
            const uint64_t av1_tgt_va = use_av1_tier3
                ? dpb_vas[final_plan->setupSlot]
                : session->av1_linear_slot_bos[final_plan->setupSlot].gpu_va;
            sdma_src_va = av1_tgt_va;
            readback_slot = (int8_t)final_plan->setupSlot;
            readback_from_dpb = use_av1_tier3;
            built = garnet_vcn5_build_av1_dec_payload_from_plan(
                final_plan, job->bitstream_bytes, session->session_handle,
                session->profile.bit_depth, use_av1_tier3, &staging_surf,
                s->msg_bo.gpu_va, av1_tgt_va,
                session->session_ctx_bo.gpu_va, s->bs_bo.gpu_va,
                session->session_ctx_bo.gpu_va + GARNET_VCN5_SESSION_CTX_BYTES,
                session->codec_ctx_bytes, s->table_bo.gpu_va, dpb_vas,
                (uint32_t *)s->ib_bo.cpu_ptr, (uint32_t)(s->ib_bo.size / 4ull), &ib_dw,
                (uint8_t *)s->msg_bo.cpu_ptr, (size_t)s->msg_bo.size,
                (uint8_t *)s->table_bo.cpu_ptr, (size_t)s->table_bo.size);
        } else {
            if (zc_mode == GARNET_VCN5_ZC_DIRECT) {
                const uint64_t imp_va = imported_bo.gpu_va + imported_plane0_off;
                built = garnet_vcn5_build_av1_dec_payload_from_plan(
                    final_plan, job->bitstream_bytes, session->session_handle,
                    session->profile.bit_depth, use_av1_tier3, &direct_surf,
                    s->msg_bo.gpu_va, imp_va,
                    session->session_ctx_bo.gpu_va, s->bs_bo.gpu_va,
                    session->session_ctx_bo.gpu_va + GARNET_VCN5_SESSION_CTX_BYTES,
                    session->codec_ctx_bytes, s->table_bo.gpu_va, dpb_vas,
                    (uint32_t *)s->ib_bo.cpu_ptr, (uint32_t)(s->ib_bo.size / 4ull), &ib_dw,
                    (uint8_t *)s->msg_bo.cpu_ptr, (size_t)s->msg_bo.size,
                    (uint8_t *)s->table_bo.cpu_ptr, (size_t)s->table_bo.size);
                if (!built) {
                    if (client_supports_sdma_copy(session->client)) {
                        zc_mode = GARNET_VCN5_ZC_SDMA;
                    } else {
                        garnet_vcn5_bo_free(session->client, &imported_bo);
                        zc_mode = GARNET_VCN5_ZC_NONE;
                    }
                }
            }
            if (!built) {
                st = ensure_pooled_bo(session->client, &s->target_bo, tgt_alloc, GARNET_VCN5_PAGE_ALIGN);
                if (st != GARNET_VCN5_OK) {
                    garnet_vcn5_bo_free(session->client, &imported_bo);
                    s->reserved = false;
                    pthread_mutex_unlock(&session->lock);
                    if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
                    return st;
                }
                sdma_src_va = s->target_bo.gpu_va;
                built = garnet_vcn5_build_av1_dec_payload_from_plan(
                    final_plan, job->bitstream_bytes, session->session_handle,
                    session->profile.bit_depth, use_av1_tier3, &staging_surf,
                    s->msg_bo.gpu_va, s->target_bo.gpu_va,
                    session->session_ctx_bo.gpu_va, s->bs_bo.gpu_va,
                    session->session_ctx_bo.gpu_va + GARNET_VCN5_SESSION_CTX_BYTES,
                    session->codec_ctx_bytes, s->table_bo.gpu_va, dpb_vas,
                    (uint32_t *)s->ib_bo.cpu_ptr, (uint32_t)(s->ib_bo.size / 4ull), &ib_dw,
                    (uint8_t *)s->msg_bo.cpu_ptr, (size_t)s->msg_bo.size,
                    (uint8_t *)s->table_bo.cpu_ptr, (size_t)s->table_bo.size);
            }
        }
    }

    if (!built || ib_dw == 0u) {
        garnet_vcn5_bo_free(session->client, &imported_bo);
        s->reserved = false;
        pthread_mutex_unlock(&session->lock);
        if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
        return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
    }

    uint64_t job_id = 0ull;
    st = session_submit_ib_retry_busy(session, &s->ib_bo, ib_dw, job->timeout_ns, true, false, &job_id);
    if (st != GARNET_VCN5_OK) {
        if (st != GARNET_VCN5_ERR_BUSY && st != GARNET_VCN5_ERR_POISONED) {
            session->poisoned = true;
            session->fallback_reason = GARNET_VCN5_FALLBACK_SUBMIT_ERROR;
        }
        garnet_vcn5_bo_free(session->client, &imported_bo);
        s->reserved = false;
        pthread_mutex_unlock(&session->lock);
        if (job->release_output_cb) job->release_output_cb(job->copy_output_ctx);
        return st;
    }

    /* Commit updated DPB state only after submit succeeds. */
    if (session->profile.codec == GARNET_VCN5_CODEC_H264) *job->h264_dpb = next_h264_dpb;
    else if (session->profile.codec == GARNET_VCN5_CODEC_HEVC) *job->h265_dpb = next_h265_dpb;
    else if (session->profile.codec == GARNET_VCN5_CODEC_AV1) {
        *job->av1_dpb = next_av1_dpb;
        if (readback_slot >= 0 && (uint32_t)readback_slot < 9u) {
            session->av1_slot_linear_in_dpb[readback_slot] = readback_from_dpb;
        }
    }

    const bool has_pending_readback =
        show_output &&
        (zc_mode == GARNET_VCN5_ZC_SDMA || job->output_buf != NULL || job->copy_output_cb != NULL);

    const uint64_t fence = session->next_fence++;
    s->in_use = true;
    s->reserved = false;
    s->is_encode = false;
    s->show_output = show_output;
    s->readback_slot = has_pending_readback ? readback_slot : -1;
    s->readback_from_dpb = has_pending_readback ? readback_from_dpb : false;
    s->zc_mode = zc_mode;
    s->fence = fence;
    s->job_id = job_id;
    s->imported_target_bo = imported_bo;
    s->imported_plane0_offset = imported_plane0_off;
    s->sdma_src_gpu_va = sdma_src_va;
    s->output_buf = job->output_buf;
    s->dst_y_pitch = output.pitch[0];
    s->dst_uv_pitch = output.pitch[1];
    s->dst_chroma_offset = (size_t)output.offset[1];
    s->copy_output_cb = job->copy_output_cb;
    s->release_output_cb = job->release_output_cb;
    s->copy_output_ctx = job->copy_output_ctx;
    s->out_width = w;
    s->out_height = h;
    s->out_y_pitch = dpb_y_pitch;
    s->out_uv_pitch = dpb_uv_pitch;
    s->out_chroma_offset = dpb_chroma_off;
    s->out_bit_depth = session->profile.bit_depth;
    s->job_timeout_ns = job->timeout_ns;
    *out_fence = fence;
    pthread_mutex_unlock(&session->lock);
    return GARNET_VCN5_OK;
}

enum garnet_vcn5_status garnet_vcn5_session_submit_encode(struct garnet_vcn5_session *session,
                                                          const struct garnet_vcn5_encode_job *job,
                                                          uint64_t *out_fence) {
    if (out_fence) *out_fence = 0ull;
    if (!session || !job || !job->input_luma || !job->input_chroma ||
        job->input_luma_bytes == 0u || job->input_chroma_bytes == 0u || !out_fence ||
        session->profile.direction != GARNET_VCN5_DIR_ENCODE) {
        return GARNET_VCN5_ERR_INVALID_ARG;
    }

    const int slot_idx = acquire_session_slot(session, job->timeout_ns);
    if (slot_idx < 0)
        return session->poisoned ? GARNET_VCN5_ERR_POISONED : GARNET_VCN5_ERR_BUSY;

    pthread_mutex_lock(&session->lock);
    struct garnet_vcn5_session_slot *s = &session->slots[slot_idx];
    if (session->poisoned || session->closing) {
        s->reserved = false;
        pthread_mutex_unlock(&session->lock);
        return GARNET_VCN5_ERR_POISONED;
    }

    const uint32_t sample_bytes = (session->profile.bit_depth >= 10u) ? 2u : 1u;
    const uint32_t w = session->profile.width;
    const uint32_t h = session->profile.height;
    const uint32_t align_w = (session->profile.codec == GARNET_VCN5_CODEC_H264) ? 16u : 64u;
    const uint32_t coded_w = align_up_u32(w, align_w);
    const uint32_t coded_h = align_up_u32(h, 16u);
    const uint32_t in_luma_pitch = job->luma_pitch ? job->luma_pitch : align_up_u32(w, 64u);
    const uint32_t in_chroma_pitch = job->chroma_pitch ? job->chroma_pitch : ((in_luma_pitch + 1u) / 2u);

    const uint64_t in_luma_req = align_up_u64((uint64_t)in_luma_pitch * h * sample_bytes, 256ull);
    const uint64_t in_chroma_req = align_up_u64((uint64_t)in_chroma_pitch * 2ull * ((h + 1u) / 2u) * sample_bytes, 256ull);
    const uint64_t in_total = align_up_u64(in_luma_req + in_chroma_req, GARNET_VCN5_PAGE_ALIGN);
    const uint32_t bs_size = (job->out_bitstream_capacity >= GARNET_VCN5_ENC_BS_MIN_BYTES &&
                              job->out_bitstream_capacity <= GARNET_VCN5_MAX_BITSTREAM_BYTES)
                                 ? (uint32_t)align_up_u64(job->out_bitstream_capacity, GARNET_VCN5_PAGE_ALIGN)
                                 : GARNET_VCN5_ENC_BS_MIN_BYTES;

    enum garnet_vcn5_status st = ensure_pooled_bo_flags(
        session->client, &s->ib_bo, GARNET_VCN5_SLOT_IB_BYTES, GARNET_VCN5_PAGE_ALIGN,
        RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE | RDNA4N_VM_PAGE_EXECUTABLE);
    if (st == GARNET_VCN5_OK)
        st = ensure_pooled_bo(session->client, &s->target_bo, in_total, GARNET_VCN5_PAGE_ALIGN);
    if (st == GARNET_VCN5_OK)
        st = ensure_pooled_bo(session->client, &s->bs_bo, bs_size, GARNET_VCN5_PAGE_ALIGN);
    if (st == GARNET_VCN5_OK)
        st = ensure_pooled_bo(session->client, &s->fb_bo, GARNET_VCN5_SLOT_FEEDBACK_BYTES, GARNET_VCN5_PAGE_ALIGN);
    if (st != GARNET_VCN5_OK) {
        s->reserved = false;
        pthread_mutex_unlock(&session->lock);
        return st;
    }

    const size_t copy_luma = (job->input_luma_bytes <= in_luma_req)
                                 ? job->input_luma_bytes
                                 : (size_t)in_luma_req;
    const size_t copy_chroma = (job->input_chroma_bytes <= in_chroma_req)
                                   ? job->input_chroma_bytes
                                   : (size_t)in_chroma_req;
    memcpy(s->target_bo.cpu_ptr, job->input_luma, copy_luma);
    memcpy((uint8_t *)s->target_bo.cpu_ptr + in_luma_req, job->input_chroma, copy_chroma);
    memset(s->fb_bo.cpu_ptr, 0, GARNET_VCN5_ENC_FEEDBACK_BYTES);

    const bool is_idr = job->force_keyframe || !session->enc_has_ref;
    const uint32_t recon_idx = session->enc_recon_idx & 1u;
    const uint32_t ref_l0_idx = session->enc_last_ref_idx & 1u;
    uint32_t frame_num = is_idr ? 0u : (session->enc_frame_num + 1u);
    int32_t poc = is_idr ? 0 : (session->enc_poc + (session->profile.codec == GARNET_VCN5_CODEC_H264 ? 2 : 1));
    uint16_t idr_id = is_idr ? (uint16_t)(session->enc_idr_id + 1u) : session->enc_idr_id;

    struct garnet_vcn5_encode_frame_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.codec = session->profile.codec;
    desc.coded_width = coded_w;
    desc.coded_height = coded_h;
    desc.pad_width = coded_w - w;
    desc.pad_height = coded_h - h;
    desc.bit_depth = session->profile.bit_depth;
    desc.full_range = session->profile.full_range;
    desc.pic_type = is_idr ? GARNET_VCN5_ENC_PIC_IDR : GARNET_VCN5_ENC_PIC_P;
    desc.task_id = session->task_counter++;
    desc.allowed_max_bs = bs_size;
    desc.bs_size = bs_size;
    desc.in_luma_pitch = in_luma_pitch;
    desc.in_chroma_pitch = in_chroma_pitch;
    desc.recon_idx = recon_idx;
    desc.num_recon_slots = 2u;
    desc.ref_l0_idx = ref_l0_idx;
    desc.session_ctx_va = session->session_ctx_bo.gpu_va;
    desc.in_luma_va = s->target_bo.gpu_va;
    desc.in_chroma_va = s->target_bo.gpu_va + in_luma_req;
    desc.bs_va = s->bs_bo.gpu_va;
    desc.fb_va = s->fb_bo.gpu_va;
    desc.dpb_luma_pitch = session->enc_dpb_pitch;
    for (uint32_t i = 0; i < 2u; ++i) {
        desc.dpb_luma_va[i] = session->enc_recon_bos[i].gpu_va;
        desc.dpb_chroma_va[i] = desc.dpb_luma_va[i] + session->enc_dpb_luma_bytes;
        desc.dpb_meta_va[i] = desc.dpb_chroma_va[i] + session->enc_dpb_chroma_bytes;
    }
    desc.frame_num = frame_num;
    desc.poc = poc;
    desc.idr_pic_id = idr_id;
    desc.qp = job->qp;
    desc.profile_idc = session->profile.profile_idc;
    desc.level_idc = session->profile.level_idc;
    desc.cabac = session->profile.cabac;
    desc.is_reference = true;
    if (job->has_rc_override) {
        const uint32_t rc_dw = garnet_vcn5_build_encode_reinit_rc_ib(
            (uint32_t *)session->session_ib_bo.cpu_ptr, (uint32_t)(session->session_ib_bo.size / 4ull),
            session->profile.codec, coded_w, coded_h, coded_w - w, coded_h - h,
            session->session_ctx_bo.gpu_va, session->task_counter++, &job->rc_override);
        if (rc_dw == 0u) {
            s->reserved = false;
            pthread_mutex_unlock(&session->lock);
            return GARNET_VCN5_ERR_INVALID_IB;
        }
        enum garnet_vcn5_status rc_st =
            session_submit_control_ib_ex(session, rc_dw, job->timeout_ns, true, false);
        if (rc_st != GARNET_VCN5_OK) {
            if (rc_st != GARNET_VCN5_ERR_BUSY && rc_st != GARNET_VCN5_ERR_POISONED) {
                session->poisoned = true;
                session->fallback_reason = GARNET_VCN5_FALLBACK_SUBMIT_ERROR;
            }
            s->reserved = false;
            pthread_mutex_unlock(&session->lock);
            return rc_st;
        }
        session->profile.rc = job->rc_override;
    }

    desc.rc = session->profile.rc;
    desc.h264_enc = job->h264_enc;
    desc.h265_enc = job->h265_enc;

    const uint32_t ib_dw = garnet_vcn5_build_encode_frame_ib(
        (uint32_t *)s->ib_bo.cpu_ptr, (uint32_t)(s->ib_bo.size / 4ull), &desc);
    if (ib_dw == 0u) {
        s->reserved = false;
        pthread_mutex_unlock(&session->lock);
        return GARNET_VCN5_ERR_INVALID_IB;
    }

    size_t param_hdr_bytes = 0u;
    if (job->prepend_param_sets && is_idr) {
        if (session->profile.codec == GARNET_VCN5_CODEC_H264) {
            param_hdr_bytes = garnet_vcn5_serialize_h264_sps_pps(
                job->h264_enc, w, h, session->profile.profile_idc, session->profile.level_idc,
                session->profile.cabac, session->profile.full_range,
                s->param_hdr, sizeof(s->param_hdr));
        } else {
            param_hdr_bytes = garnet_vcn5_serialize_hevc_vps_sps_pps(
                job->h265_enc, w, h, session->profile.bit_depth, session->profile.level_idc,
                session->profile.full_range, s->param_hdr, sizeof(s->param_hdr));
        }
        if (param_hdr_bytes == 0u) {
            s->reserved = false;
            pthread_mutex_unlock(&session->lock);
            return GARNET_VCN5_ERR_INVALID_IB;
        }
    }

    uint64_t job_id = 0ull;
    st = session_submit_ib_retry_busy(session, &s->ib_bo, ib_dw, job->timeout_ns, true, false, &job_id);
    if (st != GARNET_VCN5_OK) {
        if (st != GARNET_VCN5_ERR_BUSY && st != GARNET_VCN5_ERR_POISONED) {
            session->poisoned = true;
            session->fallback_reason = GARNET_VCN5_FALLBACK_SUBMIT_ERROR;
        }
        s->reserved = false;
        pthread_mutex_unlock(&session->lock);
        return st;
    }

    session->enc_frame_num = frame_num;
    session->enc_poc = poc;
    session->enc_idr_id = idr_id;
    session->enc_last_ref_idx = recon_idx;
    session->enc_recon_idx = (recon_idx ^ 1u);
    session->enc_has_ref = true;

    const uint64_t fence = session->next_fence++;
    s->in_use = true;
    s->reserved = false;
    s->is_encode = true;
    s->is_idr = is_idr;
    s->prepend_param_sets = job->prepend_param_sets;
    s->fence = fence;
    s->job_id = job_id;
    s->out_bitstream = job->out_bitstream;
    s->out_bitstream_capacity = job->out_bitstream_capacity;
    s->enc_bs_size = bs_size;
    s->param_hdr_bytes = param_hdr_bytes;
    *out_fence = fence;
    pthread_mutex_unlock(&session->lock);
    return GARNET_VCN5_OK;
}

enum garnet_vcn5_status garnet_vcn5_session_query_fence(struct garnet_vcn5_session *session,
                                                        uint64_t fence,
                                                        bool wait,
                                                        uint64_t timeout_ns,
                                                        bool *out_done,
                                                        size_t *out_encoded_bytes) {
    if (out_done) *out_done = false;
    if (out_encoded_bytes) *out_encoded_bytes = 0u;
    if (!session || fence == 0ull) return GARNET_VCN5_ERR_INVALID_ARG;

    pthread_mutex_lock(&session->lock);
    int idx = -1;
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
        if (session->slots[i].in_use && session->slots[i].fence == fence) {
            idx = (int)i;
            break;
        }
    }
    if (idx < 0) {
        enum garnet_vcn5_status cached_st = GARNET_VCN5_OK;
        size_t cached_enc = 0u;
        if (lookup_retired_locked(session, fence, &cached_st, &cached_enc)) {
            pthread_mutex_unlock(&session->lock);
            if (out_done) *out_done = true;
            if (out_encoded_bytes) *out_encoded_bytes = cached_enc;
            return cached_st;
        }
        const bool already_retired = (fence < session->next_fence);
        pthread_mutex_unlock(&session->lock);
        if (out_done) *out_done = already_retired;
        return already_retired ? GARNET_VCN5_OK : GARNET_VCN5_ERR_INVALID_ARG;
    }

    const uint64_t job_id = session->slots[idx].job_id;
    const uint64_t eff_timeout = wait ? (timeout_ns ? timeout_ns : GARNET_VCN5_DEFAULT_TIMEOUT_NS) : 0ull;

    /* Unlock session->lock around blocking wait_job so concurrent submitters are never stalled! */
    session->active_waiters++;
    pthread_mutex_unlock(&session->lock);

    bool done = false;
    const enum garnet_vcn5_status wst =
        garnet_vcn5_client_wait_job(session->client, job_id, eff_timeout, &done);

    pthread_mutex_lock(&session->lock);
    if (session->active_waiters > 0u) session->active_waiters--;
    if (session->active_waiters == 0u && session->closing)
        pthread_cond_broadcast(&session->waiter_cv);

    /* Re-locate slot in case another thread retired it while we waited unlocked */
    idx = -1;
    for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
        if (session->slots[i].in_use && session->slots[i].fence == fence) {
            idx = (int)i;
            break;
        }
    }
    if (idx < 0) {
        enum garnet_vcn5_status cached_st = GARNET_VCN5_OK;
        size_t cached_enc = 0u;
        if (lookup_retired_locked(session, fence, &cached_st, &cached_enc)) {
            pthread_mutex_unlock(&session->lock);
            if (out_done) *out_done = true;
            if (out_encoded_bytes) *out_encoded_bytes = cached_enc;
            return cached_st;
        }
        pthread_mutex_unlock(&session->lock);
        if (out_done) *out_done = true;
        return wst;
    }

    if (wst != GARNET_VCN5_OK) {
        session->poisoned = true;
        session->wedged = true;
        session->fallback_reason = (wst == GARNET_VCN5_ERR_TIMEOUT)
                                       ? GARNET_VCN5_FALLBACK_TIMEOUT
                                       : GARNET_VCN5_FALLBACK_WAIT_ERROR;
        /* Quarantine wedged slot BOs on timeout/wait error (ZERO UNMAP/BOFREE while GPU may DMA!). */
        destroy_slot_bos(session->client, &session->slots[idx], true);
        record_retired_locked(session, fence, wst, 0u);
        pthread_mutex_unlock(&session->lock);
        return wst;
    }

    if (!done) {
        if (out_done) *out_done = false;
        pthread_mutex_unlock(&session->lock);
        return GARNET_VCN5_OK;
    }

    size_t encoded = 0u;
    const enum garnet_vcn5_status fst = finalize_slot_locked(session, &session->slots[idx], &encoded);
    if (out_done) *out_done = true;
    if (out_encoded_bytes) *out_encoded_bytes = encoded;
    pthread_mutex_unlock(&session->lock);
    return fst;
}

enum garnet_vcn5_status garnet_vcn5_session_flush(struct garnet_vcn5_session *session,
                                                  uint64_t timeout_ns) {
    if (!session) return GARNET_VCN5_ERR_INVALID_ARG;
    const uint64_t eff_timeout = timeout_ns ? timeout_ns : GARNET_VCN5_DEFAULT_TIMEOUT_NS;

    for (;;) {
        uint64_t fence = 0ull;
        pthread_mutex_lock(&session->lock);
        for (uint32_t i = 0; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
            if (session->slots[i].in_use) {
                fence = session->slots[i].fence;
                break;
            }
        }
        pthread_mutex_unlock(&session->lock);
        if (fence == 0ull) return GARNET_VCN5_OK;

        bool done = false;
        size_t enc_b = 0u;
        const enum garnet_vcn5_status st =
            garnet_vcn5_session_query_fence(session, fence, true, eff_timeout, &done, &enc_b);
        if (st != GARNET_VCN5_OK) return st;
    }
}

void garnet_vcn5_session_get_stats(const struct garnet_vcn5_session *session,
                                   struct garnet_vcn5_stats *out_stats) {
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!session) return;
    if (session->client) {
        garnet_vcn5_client_get_stats(session->client, out_stats);
    }
    pthread_mutex_lock((pthread_mutex_t *)&session->lock);
    out_stats->total_zero_copy_direct = session->total_zero_copy_direct;
    out_stats->total_zero_copy_sdma = session->total_zero_copy_sdma;
    out_stats->total_cpu_copy_fallbacks = session->total_cpu_copy_fallbacks;
    if (session->fallback_reason != GARNET_VCN5_FALLBACK_NONE) {
        out_stats->fallback_reason = session->fallback_reason;
    }
    pthread_mutex_unlock((pthread_mutex_t *)&session->lock);
}
