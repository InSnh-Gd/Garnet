/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Direct Native VCN 5.0 userspace client, unified-ring RB_CMD / DEC_MSG / ENC_MSG
 * IB builder, multi-concurrent (up to RDNA4N_VCN_MAX_INFLIGHT) per-job fence
 * scheduler, and strict fail-closed automatic fallback policy to RADV Vulkan Video.
 */
#include "garnet_vcn5_native.h"

#include <ctype.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <unistd.h>
#endif

#define GARNET_VCN5_SERVICE_NAME        "GarnetAccelerator"
#define GARNET_VCN5_MAX_TRACKED_BOS     256u
#define GARNET_VCN5_PAGE_ALIGN          4096ull
#define GARNET_VCN5_DESC_ALIGN          256ull
#define GARNET_VCN5_SLOT_IB_BYTES       8192u
#define GARNET_VCN5_SLOT_MSG_BYTES      8192u
#define GARNET_VCN5_SLOT_TABLE_BYTES    24576u
#define GARNET_VCN5_SLOT_FEEDBACK_BYTES 4096u
#define GARNET_VCN5_MAX_BITSTREAM_BYTES (32u << 20)
#define GARNET_VCN5_ENC_BS_MIN_BYTES    (1u << 20)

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
            /* VP9 and other codecs route to RADV Vulkan Video fallback. */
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
        /* AV1 encode and edge profiles route to RADV Vulkan Video fallback. */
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
    /* H.264 */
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
    if (!ib_words || max_words < GARNET_VCN5_DEC_SESSION_IB_DW ||
        !msg_words || max_msg_words < GARNET_VCN5_DEC_SESSION_MSG_DW ||
        session_handle == 0u ||
        msg_va == 0ull || (msg_va & 255ull) != 0ull ||
        session_ctx_va == 0ull || (session_ctx_va & 255ull) != 0ull) {
        return 0u;
    }
    const uint32_t st = decode_stream_type(codec);
    if (!destroy) {
        if (st == 0u || width == 0u || height == 0u) return 0u;
        const uint32_t max_w = (codec == GARNET_VCN5_CODEC_H264) ? 4096u : 8192u;
        const uint32_t max_h = (codec == GARNET_VCN5_CODEC_H264) ? 4096u : 4352u;
        if (width > max_w || height > max_h) return 0u;
    }

    memset(ib_words, 0, GARNET_VCN5_DEC_SESSION_IB_DW * sizeof(uint32_t));
    ib_words[0] = 16u;
    ib_words[1] = GARNET_VCN5_PKT_ENGINE_INFO;
    ib_words[2] = GARNET_VCN5_ENGINE_DECODE;
    ib_words[3] = GARNET_VCN5_DEC_SESSION_IB_DW * 4u;
    ib_words[4] = 140u;
    ib_words[5] = 1u; /* RDECODE_IB_PARAM_DECODE_BUFFER */
    ib_words[6] = GARNET_VCN5_DEC_FLAG_SESSION_MSG;
    ib_words[7] = hi32(msg_va);
    ib_words[8] = lo32(msg_va);
    ib_words[13] = hi32(session_ctx_va);
    ib_words[14] = lo32(session_ctx_va);

    memset(msg_words, 0, GARNET_VCN5_DEC_SESSION_MSG_DW * sizeof(uint32_t));
    msg_words[0] = 40u;
    msg_words[4] = session_handle;
    msg_words[5] = 0u;
    if (destroy) {
        msg_words[1] = 24u;
        msg_words[2] = 0u;
        msg_words[3] = 2u; /* RDECODE_MSG_DESTROY */
    } else {
        msg_words[1] = GARNET_VCN5_DEC_SESSION_MSG_DW * 4u;
        msg_words[2] = 1u;
        msg_words[3] = 0u; /* RDECODE_MSG_CREATE */
        msg_words[6] = 1u; /* RDECODE_MESSAGE_CREATE */
        msg_words[7] = 40u;
        msg_words[8] = 16u;
        msg_words[9] = 0u;
        msg_words[10] = st;
        msg_words[11] = 0u;
        msg_words[12] = width;
        msg_words[13] = height;
    }
    return GARNET_VCN5_DEC_SESSION_IB_DW;
}

uint32_t garnet_vcn5_build_decode_frame_ib(uint32_t *ib_words, uint32_t max_words,
                                           uint32_t *msg_words, uint32_t max_msg_words,
                                           const struct garnet_vcn5_decode_frame_desc *d) {
    if (!ib_words || !msg_words || !d || d->session_handle == 0u ||
        d->width == 0u || d->height == 0u || d->bitstream_bytes == 0u ||
        d->msg_va == 0ull || (d->msg_va & 255ull) != 0ull ||
        d->session_ctx_va == 0ull || (d->session_ctx_va & 255ull) != 0ull ||
        d->codec_ctx_va != d->session_ctx_va + GARNET_VCN5_SESSION_CTX_BYTES ||
        d->bitstream_va == 0ull || d->target_va == 0ull ||
        d->table_va == 0ull || (d->table_va & 255ull) != 0ull) {
        return 0u;
    }

    const bool av1 = (d->codec == GARNET_VCN5_CODEC_AV1);
    const bool hevc = (d->codec == GARNET_VCN5_CODEC_HEVC);
    const bool h264 = (d->codec == GARNET_VCN5_CODEC_H264);
    if (!av1 && !hevc && !h264) return 0u;

    const bool tier3 = av1 && d->av1_tier3;
    const bool probability = av1;
    const bool ten_bit = (d->bit_depth == 10u);
    if ((h264 && ten_bit) || (!ten_bit && d->bit_depth != 8u)) return 0u;
    const uint32_t sample_bytes = ten_bit ? 2u : 1u;

    const uint32_t max_w = h264 ? 4096u : 8192u;
    const uint32_t max_h = h264 ? 4096u : 4352u;
    if (d->width > max_w || d->height > max_h) return 0u;

    const uint32_t frame_flags = tier3 ? GARNET_VCN5_DEC_FLAG_AV1_TIER3
                               : probability ? GARNET_VCN5_DEC_FLAG_PROBABILITY
                                             : GARNET_VCN5_DEC_FLAG_SCALING;
    const uint32_t msg_bytes = tier3 ? GARNET_VCN5_DEC_MSG_AV1_T3_BYTES
                             : av1   ? GARNET_VCN5_DEC_MSG_AV1_BYTES
                             : hevc  ? GARNET_VCN5_DEC_MSG_HEVC_BYTES
                                     : GARNET_VCN5_DEC_MSG_AVC_BYTES;
    const uint32_t msg_words_need = msg_bytes / 4u;
    if (max_msg_words < msg_words_need) return 0u;

    const uint32_t t3_refs = tier3 ? d->av1_t3_ref_count : 0u;
    if (tier3 && t3_refs > 9u) return 0u;
    const uint32_t frame_words = tier3 ? (43u + 16u * t3_refs) : 39u;
    if (max_words < frame_words) return 0u;

    /* Validate target geometry strictly matching stage_decode_frame(). */
    const uint32_t y_rows = tier3 ? align_up_u32(d->height, 16u / sample_bytes) : d->height;
    const uint32_t uv_rows = tier3 ? align_up_u32((d->height + 1u) / 2u, 8u) : ((d->height + 1u) / 2u);
    if (d->y_pitch < d->width || d->y_pitch > 65536u ||
        d->uv_pitch < (d->width + 1u) / 2u || d->uv_pitch > 32768u) {
        return 0u;
    }
    if (tier3 && ((d->y_pitch % 16u) != 0u || (d->uv_pitch % (16u / sample_bytes)) != 0u ||
                  ((d->target_va | d->chroma_offset) & 255ull) != 0ull)) {
        return 0u;
    }
    const uint64_t min_luma = (uint64_t)d->y_pitch * y_rows * sample_bytes;
    const uint64_t min_chroma = (uint64_t)d->uv_pitch * 2ull * uv_rows * sample_bytes;
    if (d->chroma_offset < min_luma || d->chroma_offset > d->target_bytes ||
        min_chroma > (uint64_t)d->target_bytes - d->chroma_offset) {
        return 0u;
    }

    const uint32_t dpb_array_size = probability ? 8u
                                  : hevc ? (d->dpb_array_size >= 1u && d->dpb_array_size <= 15u ? d->dpb_array_size : 4u)
                                         : (d->dpb_array_size >= 1u && d->dpb_array_size <= 16u ? d->dpb_array_size : 4u);
    const uint32_t cur_slot = d->current_slot;
    if (cur_slot > (probability ? 8u : 16u)) return 0u;
    const uint32_t active_refs = h264 ? d->active_ref_count : dpb_array_size;
    if (h264 && active_refs > dpb_array_size) return 0u;

    uint32_t slots = probability ? dpb_array_size : hevc ? dpb_array_size : (dpb_array_size + 1u);
    if (slots <= cur_slot) slots = cur_slot + 1u;
    const uint32_t min_ctx = compute_decode_context_bytes(d->codec, d->width, d->height, d->bit_depth, slots);
    if (d->codec_ctx_bytes < min_ctx) return 0u;

    if (!tier3 && (d->dpb_current_va == 0ull || (d->dpb_current_va & 255ull) != 0ull)) return 0u;

    /* ---- Build IB frame ---- */
    memset(ib_words, 0, frame_words * sizeof(uint32_t));
    ib_words[0] = 16u;
    ib_words[1] = GARNET_VCN5_PKT_ENGINE_INFO;
    ib_words[2] = GARNET_VCN5_ENGINE_DECODE;
    ib_words[3] = frame_words * 4u;
    ib_words[4] = 140u;
    ib_words[5] = 1u;
    ib_words[6] = frame_flags;
    ib_words[7] = hi32(d->msg_va);
    ib_words[8] = lo32(d->msg_va);
    ib_words[11] = hi32(d->target_va);
    ib_words[12] = lo32(d->target_va);
    ib_words[13] = hi32(d->session_ctx_va);
    ib_words[14] = lo32(d->session_ctx_va);
    ib_words[15] = hi32(d->bitstream_va);
    ib_words[16] = lo32(d->bitstream_va);
    ib_words[17] = hi32(d->codec_ctx_va);
    ib_words[18] = lo32(d->codec_ctx_va);
    const uint32_t table_word = probability ? 23u : 27u;
    ib_words[table_word] = hi32(d->table_va);
    ib_words[table_word + 1u] = lo32(d->table_va);

    /* ---- Build DEC_MSG buffer ---- */
    memset(msg_words, 0, msg_bytes);
    const uint32_t decode_off = tier3 ? 56u : 72u;
    const uint32_t codec_off = tier3 ? 244u : 428u;
    const uint32_t codec_msg_id = av1 ? 0x11u : hevc ? 0xdu : 6u;

    msg_words[0] = 40u;
    msg_words[1] = msg_bytes;
    msg_words[2] = tier3 ? 2u : 3u;
    msg_words[3] = 1u; /* RDECODE_MSG_DECODE */
    msg_words[4] = d->session_handle;
    msg_words[5] = 0u;

    msg_words[6] = 2u;
    msg_words[7] = decode_off;
    msg_words[8] = 188u;
    msg_words[9] = 0u;
    msg_words[10] = codec_msg_id;
    msg_words[11] = codec_off;
    msg_words[12] = msg_bytes - codec_off;
    msg_words[13] = 0u;
    if (!tier3) {
        msg_words[14] = 0x10u;
        msg_words[15] = 260u;
        msg_words[16] = 168u;
        msg_words[17] = 0u;
    }

    uint32_t *dec = msg_words + decode_off / 4u;
    dec[0] = decode_stream_type(d->codec);
    dec[1] = tier3 ? 0x200u : 1u;
    dec[2] = d->width;
    dec[3] = d->height;
    dec[4] = d->bitstream_bytes;
    dec[6] = d->target_bytes;
    dec[9] = d->codec_ctx_bytes;
    dec[10] = GARNET_VCN5_SESSION_CTX_BYTES;
    dec[17] = frame_flags & ~GARNET_VCN5_DEC_FLAG_SESSION;
    dec[18] = d->y_pitch;
    dec[19] = y_rows;
    dec[21] = 0u;
    dec[22] = 3u;
    dec[25] = d->y_pitch;
    dec[26] = d->uv_pitch;
    dec[28] = 0u;
    dec[29] = 3u;
    dec[36] = d->chroma_offset;
    dec[40] = 1u;
    dec[41] = d->uv_pitch;

    if (!tier3) {
        uint32_t *dpb = msg_words + 260u / 4u;
        const uint32_t dpb_luma_bytes = d->chroma_offset;
        const uint32_t dpb_chroma_bytes = d->target_bytes - d->chroma_offset;
        dpb[0] = 0u;
        dpb[1] = d->y_pitch;
        dpb[2] = y_rows;
        dpb[3] = dpb_luma_bytes;
        dpb[4] = d->uv_pitch;
        dpb[5] = uv_rows;
        dpb[6] = dpb_chroma_bytes;
        dpb[7] = dpb_array_size;
        dpb[8] = lo32(d->dpb_current_va);
        dpb[9] = hi32(d->dpb_current_va);
        for (uint32_t i = 0u; i < 16u; ++i) {
            const uint64_t rva = (i < active_refs) ? d->ref_vas[i] : 0ull;
            if (rva != 0ull) {
                if ((rva & 255ull) != 0ull) return 0u;
                dpb[10u + i] = lo32(rva);
                dpb[26u + i] = hi32(rva);
            }
        }
    }

    uint32_t *cw = msg_words + codec_off / 4u;
    uint8_t *cb = (uint8_t *)cw;

    if (h264) {
        cb[16] = 1u;
        cb[17] = 0u;
        cb[18] = 0u;
        cb[22] = (uint8_t)dpb_array_size;
        cw[464u / 4u] = cur_slot;
        cw[468u / 4u] = active_refs;
        for (uint32_t i = 0u; i < 16u; ++i) {
            if (i < active_refs) {
                if ((d->ref_slots[i] & 0x7fu) > 16u) return 0u;
                cb[472u + i] = d->ref_slots[i];
            } else {
                cb[472u + i] = 0xffu;
            }
        }
    } else if (hevc) {
        cb[8] = 1u;
        cb[9] = ten_bit ? 2u : 0u;
        cb[10] = cb[9];
        cb[12] = (uint8_t)(dpb_array_size - 1u);
        cb[118] = (uint8_t)cur_slot;
        cb[238] = ten_bit ? 1u : 0u;
        cb[239] = ten_bit ? 1u : 0u;
        cb[240] = 0u;
        cb[241] = 0u;
        for (uint32_t i = 0u; i < 15u; ++i) {
            if (i < dpb_array_size && d->ref_vas[i] != 0ull) {
                cb[124u + i] = (d->ref_slots[i] <= 16u) ? d->ref_slots[i] : (uint8_t)i;
            } else {
                cb[124u + i] = 0x7fu;
            }
        }
        for (uint32_t e = 204u; e < 228u; ++e) cb[e] = 0xffu;
    } else {
        /* AV1 (Tier-2 or Tier-3) matching validate_av1_codec() + validate_av1_tiles(). */
        const uint32_t cols = (d->av1_tile_cols >= 1u && d->av1_tile_cols <= 64u) ? d->av1_tile_cols : 1u;
        const uint32_t rows = (d->av1_tile_rows >= 1u && d->av1_tile_rows <= 64u) ? d->av1_tile_rows : 1u;
        if (cols * rows > 256u) return 0u;
        const uint32_t sb = d->av1_sb_128 ? 128u : 64u;
        const uint32_t sb_cols = (d->width + sb - 1u) / sb;
        const uint32_t sb_rows = (d->height + sb - 1u) / sb;
        if (cols > sb_cols || rows > sb_rows) return 0u;

        const uint8_t bd_code = ten_bit ? 2u : 0u;
        cb[12] = 0u;
        cb[16] = (uint8_t)cur_slot;
        cb[17] = d->av1_sb_128 ? 1u : 0u;
        cb[45] = (uint8_t)cols;
        cb[46] = (uint8_t)rows;
        cb[49] = 1u;
        cw[52u / 4u] = 0xffu;
        cw[56u / 4u] = 0u;

        /* Evenly partitioned superblock tile starts: starts[0]=0, starts[cols]=sb_cols. */
        for (uint32_t c = 0u; c <= cols; ++c) {
            cw[60u / 4u + c] = (c * sb_cols) / cols;
        }
        for (uint32_t r = 0u; r <= rows; ++r) {
            cw[320u / 4u + r] = (r * sb_rows) / rows;
        }

        cw[580u / 4u] = d->width;
        cw[584u / 4u] = d->height;
        cw[588u / 4u] = d->width;
        cw[592u / 4u] = d->height;
        cw[596u / 4u] = d->width;
        cb[600] = 8u; /* denominator */

        /* Assign 8 unique reference slot IDs in 0..8 excluding cur_slot. */
        uint32_t slot_val = 0u;
        for (uint32_t i = 0u; i < 8u; ++i) {
            if (slot_val == cur_slot) ++slot_val;
            cb[602u + i] = (uint8_t)slot_val++;
        }
        for (uint32_t f = 644u; f < 651u; ++f) cb[f] = 0x7fu;

        cb[658] = bd_code;
        cb[659] = bd_code;
        cb[996] = ten_bit ? 1u : 0u;
        cb[997] = ten_bit ? 1u : 0u;

        const uint32_t total_tiles = cols * rows;
        const uint32_t base_off = d->av1_tile_offset;
        const uint32_t avail_bs = (d->av1_tile_size != 0u)
                                      ? d->av1_tile_size
                                      : (d->bitstream_bytes > base_off ? d->bitstream_bytes - base_off : 0u);
        if (avail_bs < total_tiles || base_off > d->bitstream_bytes ||
            avail_bs > d->bitstream_bytes - base_off) {
            return 0u;
        }
        cw[1172u / 4u] = base_off;
        uint32_t cursor = base_off;
        for (uint32_t t = 0u; t < total_tiles; ++t) {
            const uint32_t rem_tiles = total_tiles - t;
            const uint32_t rem_bytes = (base_off + avail_bs) - cursor;
            const uint32_t sz = (t + 1u == total_tiles) ? rem_bytes : (rem_bytes / rem_tiles);
            if (sz == 0u) return 0u;
            cw[1528u / 4u + 2u * t] = cursor;
            cw[1528u / 4u + 2u * t + 1u] = sz;
            cursor += sz;
        }

        if (tier3) {
            const uint32_t t3_bytes = (frame_words - 39u) * 4u;
            ib_words[39] = t3_bytes;
            ib_words[40] = 0xcu;
            ib_words[41] = t3_bytes - 8u;
            ib_words[42] = t3_refs;
            for (uint32_t i = 0u; i < t3_refs; ++i) {
                uint32_t *ref = ib_words + 43u + i * 16u;
                const uint64_t lva = d->av1_t3_luma_vas[i];
                const uint64_t cva = d->av1_t3_chroma_vas[i];
                const uint32_t l_sz = (uint32_t)((uint64_t)d->y_pitch * y_rows * sample_bytes);
                const uint32_t c_sz = (uint32_t)((uint64_t)d->uv_pitch * uv_rows * (2u * sample_bytes));
                if (d->av1_t3_slots[i] > 8u || lva == 0ull || cva == 0ull ||
                    (lva & 255ull) != 0ull || (cva & 255ull) != 0ull) {
                    return 0u;
                }
                ref[0] = d->av1_t3_slots[i];
                ref[1] = d->y_pitch;
                ref[2] = y_rows;
                ref[3] = l_sz;
                ref[4] = hi32(lva);
                ref[5] = lo32(lva);
                ref[6] = d->uv_pitch;
                ref[7] = uv_rows;
                ref[8] = c_sz;
                ref[9] = hi32(cva);
                ref[10] = lo32(cva);
            }
        }
    }

    return frame_words;
}

uint32_t garnet_vcn5_build_encode_session_ib(uint32_t *ib_words, uint32_t max_words,
                                             bool close_session,
                                             enum garnet_vcn5_codec codec,
                                             uint32_t coded_w, uint32_t coded_h,
                                             uint32_t pad_w, uint32_t pad_h,
                                             uint64_t session_ctx_va, uint32_t task_id) {
    if (!ib_words || session_ctx_va == 0ull || (session_ctx_va & 255ull) != 0ull) return 0u;
    if (codec != GARNET_VCN5_CODEC_H264 && codec != GARNET_VCN5_CODEC_HEVC) return 0u;
    const uint32_t std = (codec == GARNET_VCN5_CODEC_H264) ? GARNET_VCN5_ENC_STD_AVC : GARNET_VCN5_ENC_STD_HEVC;
    const uint32_t max_w = (codec == GARNET_VCN5_CODEC_H264) ? 4096u : 8192u;
    const uint32_t max_h = (codec == GARNET_VCN5_CODEC_H264) ? 4096u : 4352u;
    if (!close_session) {
        if (coded_w == 0u || coded_h == 0u || coded_w > max_w || coded_h > max_h ||
            pad_w >= coded_w || pad_h >= coded_h) {
            return 0u;
        }
    }

    const uint32_t total_words = close_session ? 17u : 33u;
    if (max_words < total_words) return 0u;
    memset(ib_words, 0, total_words * sizeof(uint32_t));

    ib_words[0] = 16u;
    ib_words[1] = GARNET_VCN5_PKT_ENGINE_INFO;
    ib_words[2] = GARNET_VCN5_ENGINE_ENCODE;
    ib_words[3] = total_words * 4u;

    /* RENCODE_IB_PARAM_SESSION_INFO (24 B = 6 dw) */
    ib_words[4] = 24u;
    ib_words[5] = GARNET_VCN5_ENC_OP_SESSION_INFO;
    ib_words[6] = GARNET_VCN5_ENC_IFACE_VER;
    ib_words[7] = hi32(session_ctx_va);
    ib_words[8] = lo32(session_ctx_va);
    ib_words[9] = 0u;

    /* RENCODE_IB_PARAM_TASK_INFO (20 B = 5 dw) */
    ib_words[10] = 20u;
    ib_words[11] = GARNET_VCN5_ENC_OP_TASK_INFO;
    ib_words[12] = (total_words - 10u) * 4u;
    ib_words[13] = task_id;
    ib_words[14] = 0u; /* feedback_allowed = 0 for init/close */

    uint32_t cur = 15u;
    if (!close_session) {
        /* SESSION_INIT (48 B = 12 dw) */
        ib_words[cur + 0u] = 48u;
        ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_SESSION_INIT;
        ib_words[cur + 2u] = std;
        ib_words[cur + 3u] = coded_w;
        ib_words[cur + 4u] = coded_h;
        ib_words[cur + 5u] = pad_w;
        ib_words[cur + 6u] = pad_h;
        cur += 12u;

        /* LAYER_CONTROL (16 B = 4 dw) */
        ib_words[cur + 0u] = 16u;
        ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_LAYER_CTRL;
        ib_words[cur + 2u] = 1u;
        ib_words[cur + 3u] = 1u;
        cur += 4u;
    }

    ib_words[cur + 0u] = 8u;
    ib_words[cur + 1u] = close_session ? GARNET_VCN5_ENC_OP_CLOSE : GARNET_VCN5_ENC_OP_INITIALIZE;
    cur += 2u;
    return cur;
}

uint32_t garnet_vcn5_build_encode_frame_ib(uint32_t *ib_words, uint32_t max_words,
                                           const struct garnet_vcn5_encode_frame_desc *d) {
    if (!ib_words || !d) return 0u;
    if (d->codec != GARNET_VCN5_CODEC_H264 && d->codec != GARNET_VCN5_CODEC_HEVC) return 0u;
    const bool h264 = (d->codec == GARNET_VCN5_CODEC_H264);
    const bool ten_bit = (d->bit_depth == 10u);
    if ((h264 && ten_bit) || (!ten_bit && d->bit_depth != 8u)) return 0u;
    if (d->pic_type != GARNET_VCN5_ENC_PIC_IDR && d->pic_type != GARNET_VCN5_ENC_PIC_P) return 0u;

    const uint32_t max_w = h264 ? 4096u : 8192u;
    const uint32_t max_h = h264 ? 4096u : 4352u;
    if (d->coded_width == 0u || d->coded_height == 0u ||
        d->coded_width > max_w || d->coded_height > max_h ||
        d->pad_width >= d->coded_width || d->pad_height >= d->coded_height) {
        return 0u;
    }
    const uint32_t pic_w = d->coded_width - d->pad_width;
    if (d->session_ctx_va == 0ull || (d->session_ctx_va & 255ull) != 0ull ||
        d->in_luma_va == 0ull || (d->in_luma_va & 3ull) != 0ull ||
        d->in_chroma_va == 0ull || (d->in_chroma_va & 3ull) != 0ull ||
        d->bs_va == 0ull || (d->bs_va & 3ull) != 0ull ||
        d->fb_va == 0ull || (d->fb_va & 3ull) != 0ull ||
        d->allowed_max_bs == 0u || d->allowed_max_bs > d->bs_size ||
        d->in_luma_pitch < pic_w || d->in_luma_pitch > 65536u ||
        d->in_chroma_pitch < (pic_w + 1u) / 2u || d->in_chroma_pitch > 32768u ||
        d->num_recon_slots == 0u || d->num_recon_slots > 2u ||
        d->recon_idx >= d->num_recon_slots) {
        return 0u;
    }
    if (d->pic_type == GARNET_VCN5_ENC_PIC_P &&
        (d->ref_l0_idx >= d->num_recon_slots || d->ref_l0_idx == d->recon_idx)) {
        return 0u;
    }

    const uint32_t dpb_aligned_w = align_up_u32(pic_w, 64u);
    const uint32_t min_dpb_pitch = align_up_u32(dpb_aligned_w, 256u);
    if (d->dpb_luma_pitch < min_dpb_pitch || (d->dpb_luma_pitch & 255u) != 0u ||
        d->dpb_luma_pitch > 65536u) {
        return 0u;
    }

    /* Compute total dword count:
     * 15 (hdr+sess+task) + 12 (0x03) + 4 (0x04) + 9 (0x0c) + 7 (0x0d) + 12 (0x0f)
     * + 1031 (0x11) + 7 (0x12) + 7 (0x15) + codec_dw + 2 (0x01000003). */
    const uint32_t codec_dw = h264 ? (12u + 77u) : 19u;
    const uint32_t total_words = 15u + 12u + 4u + 9u + 7u + 12u + 1031u + 7u + 7u + codec_dw + 2u;
    if (max_words < total_words) return 0u;

    memset(ib_words, 0, total_words * sizeof(uint32_t));
    ib_words[0] = 16u;
    ib_words[1] = GARNET_VCN5_PKT_ENGINE_INFO;
    ib_words[2] = GARNET_VCN5_ENGINE_ENCODE;
    ib_words[3] = total_words * 4u;

    ib_words[4] = 24u;
    ib_words[5] = GARNET_VCN5_ENC_OP_SESSION_INFO;
    ib_words[6] = GARNET_VCN5_ENC_IFACE_VER;
    ib_words[7] = hi32(d->session_ctx_va);
    ib_words[8] = lo32(d->session_ctx_va);
    ib_words[9] = 0u;

    ib_words[10] = 20u;
    ib_words[11] = GARNET_VCN5_ENC_OP_TASK_INFO;
    ib_words[12] = (total_words - 10u) * 4u;
    ib_words[13] = d->task_id;
    ib_words[14] = 1u; /* feedback_allowed = 1 */

    uint32_t cur = 15u;

    /* 0x03 SESSION_INIT (48 B) */
    ib_words[cur + 0u] = 48u;
    ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_SESSION_INIT;
    ib_words[cur + 2u] = h264 ? GARNET_VCN5_ENC_STD_AVC : GARNET_VCN5_ENC_STD_HEVC;
    ib_words[cur + 3u] = d->coded_width;
    ib_words[cur + 4u] = d->coded_height;
    ib_words[cur + 5u] = d->pad_width;
    ib_words[cur + 6u] = d->pad_height;
    cur += 12u;

    /* 0x04 LAYER_CONTROL (16 B) */
    ib_words[cur + 0u] = 16u;
    ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_LAYER_CTRL;
    ib_words[cur + 2u] = 1u;
    ib_words[cur + 3u] = 1u;
    cur += 4u;

    /* 0x0c INPUT_FORMAT (36 B) */
    ib_words[cur + 0u] = 36u;
    ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_INPUT_FMT;
    ib_words[cur + 2u] = 0u; /* vol */
    ib_words[cur + 3u] = 0u; /* space: YUV */
    ib_words[cur + 4u] = 0u; /* range */
    ib_words[cur + 5u] = 0u; /* sub: 4:2:0 */
    ib_words[cur + 6u] = 0u; /* loc */
    ib_words[cur + 7u] = ten_bit ? 1u : 0u;
    ib_words[cur + 8u] = ten_bit ? 1u : 0u;
    cur += 9u;

    /* 0x0d OUTPUT_FORMAT (28 B) */
    ib_words[cur + 0u] = 28u;
    ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_OUTPUT_FMT;
    ib_words[cur + 2u] = 0u;
    ib_words[cur + 3u] = d->full_range ? 1u : 0u;
    ib_words[cur + 4u] = 0u;
    ib_words[cur + 5u] = 0u;
    ib_words[cur + 6u] = ten_bit ? 1u : 0u;
    cur += 7u;

    /* 0x0f ENCODE_PARAMS (48 B) */
    ib_words[cur + 0u] = 48u;
    ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_ENC_PARAMS;
    ib_words[cur + 2u] = d->pic_type;
    ib_words[cur + 3u] = d->allowed_max_bs;
    ib_words[cur + 4u] = hi32(d->in_luma_va);
    ib_words[cur + 5u] = lo32(d->in_luma_va);
    ib_words[cur + 6u] = hi32(d->in_chroma_va);
    ib_words[cur + 7u] = lo32(d->in_chroma_va);
    ib_words[cur + 8u] = d->in_luma_pitch;
    ib_words[cur + 9u] = d->in_chroma_pitch;
    ib_words[cur + 10u] = 0u;
    ib_words[cur + 11u] = d->recon_idx;
    cur += 12u;

    /* 0x11 ENCODE_CONTEXT_BUFFER (4124 B = 1031 dw) */
    ib_words[cur + 0u] = 4124u;
    ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_CTX_BUFFER;
    ib_words[cur + 2u] = 0u;
    ib_words[cur + 3u] = 0u;
    ib_words[cur + 4u] = d->num_recon_slots;
    for (uint32_t i = 0u; i < d->num_recon_slots; ++i) {
        const uint64_t lva = d->dpb_luma_va[i];
        const uint64_t cva = d->dpb_chroma_va[i];
        const uint64_t mva = d->dpb_meta_va[i];
        if (lva == 0ull || (lva & 255ull) != 0ull ||
            cva == 0ull || (cva & 255ull) != 0ull || cva <= lva ||
            mva == 0ull || (mva & 255ull) != 0ull || mva <= cva) {
            return 0u;
        }
        uint32_t *s = ib_words + cur + 5u + i * 15u;
        s[0] = hi32(lva);
        s[1] = lo32(lva);
        s[2] = d->dpb_luma_pitch;
        s[3] = hi32(cva);
        s[4] = lo32(cva);
        s[5] = d->dpb_luma_pitch / 2u;
        s[9] = 1u;
        s[10] = hi32(mva);
        s[11] = lo32(mva);
        s[12] = GARNET_VCN5_ENC_META_BASE_BYTES;
        s[13] = GARNET_VCN5_ENC_META_BASE_BYTES + GARNET_VCN5_ENC_AV1_CDF_CTX_B;
        s[14] = 0u;
    }
    cur += 1031u;

    /* 0x12 VIDEO_BITSTREAM_BUFFER (28 B) */
    ib_words[cur + 0u] = 28u;
    ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_BITSTREAM;
    ib_words[cur + 2u] = 0u;
    ib_words[cur + 3u] = hi32(d->bs_va);
    ib_words[cur + 4u] = lo32(d->bs_va);
    ib_words[cur + 5u] = d->bs_size;
    ib_words[cur + 6u] = 0u;
    cur += 7u;

    /* 0x15 FEEDBACK_BUFFER (28 B) */
    ib_words[cur + 0u] = 28u;
    ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_FEEDBACK;
    ib_words[cur + 2u] = 0u;
    ib_words[cur + 3u] = hi32(d->fb_va);
    ib_words[cur + 4u] = lo32(d->fb_va);
    ib_words[cur + 5u] = 16u;
    ib_words[cur + 6u] = GARNET_VCN5_ENC_FEEDBACK_BYTES;
    cur += 7u;

    if (h264) {
        /* 0x00200002 H264_SPEC_MISC (48 B = 12 dw) */
        ib_words[cur + 0u] = 48u;
        ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_H264_SPEC;
        ib_words[cur + 6u] = 1u;
        ib_words[cur + 7u] = 1u;
        ib_words[cur + 10u] = 0u; /* b_picture_enabled = 0 */
        cur += 12u;

        /* 0x00200003 H264_ENCODE_PARAMS (308 B = 77 dw) */
        ib_words[cur + 0u] = 308u;
        ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_H264_PIC_CTRL;
        if (d->pic_type == GARNET_VCN5_ENC_PIC_P) {
            ib_words[cur + 7u] = d->ref_l0_idx;
            ib_words[cur + 39u] = 1u; /* num_l0 */
        }
        cur += 77u;
    } else {
        /* 0x00100004 HEVC_ENCODE_PARAMS (76 B = 19 dw) */
        ib_words[cur + 0u] = 76u;
        ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_HEVC_PIC_CTRL;
        if (d->pic_type == GARNET_VCN5_ENC_PIC_P) {
            ib_words[cur + 2u] = d->ref_l0_idx;
            ib_words[cur + 17u] = 1u; /* num_l0 */
        }
        cur += 19u;
    }

    /* 0x01000003 OP_ENCODE (8 B = 2 dw) */
    ib_words[cur + 0u] = 8u;
    ib_words[cur + 1u] = GARNET_VCN5_ENC_OP_ENCODE;
    cur += 2u;
    return cur;
}

bool garnet_vcn5_validate_ib(const uint32_t *words, uint32_t word_count, uint32_t engine_mask) {
    if (!garnet_vcn_validate_rb_cmd_buf(words, word_count)) return false;
    uint32_t off = 0u;
    while (off < word_count) {
        if (word_count - off < 4u) return false;
        if (words[off] != 16u || words[off + 1u] != GARNET_VCN5_PKT_ENGINE_INFO) return false;
        const uint32_t eng = words[off + 2u];
        if (eng < 1u || eng > 3u || (engine_mask != 0u && (engine_mask & (1u << eng)) == 0u)) {
            return false;
        }
        const uint32_t frame_bytes = words[off + 3u];
        if ((frame_bytes & 3u) != 0u) return false;
        const uint32_t frame_words = frame_bytes / 4u;
        if (frame_words < 6u || frame_words > word_count - off) return false;
        uint32_t sub = 4u;
        while (sub < frame_words) {
            if (frame_words - sub < 2u) return false;
            const uint32_t pkt_bytes = words[off + sub];
            const uint32_t pkt_op = words[off + sub + 1u];
            if (pkt_bytes < 8u || (pkt_bytes & 3u) != 0u ||
                pkt_bytes / 4u > frame_words - sub ||
                pkt_op == GARNET_VCN5_PKT_ENGINE_INFO ||
                pkt_op == GARNET_VCN5_PKT_SIGNATURE ||
                pkt_op == 0xFFFFFFFFu) {
                return false;
            }
            sub += pkt_bytes / 4u;
        }
        if (sub != frame_words) return false;
        off += frame_words;
    }
    return off == word_count;
}

/* ---- Low-Level 'GRNT' ABI v2.0 Client & 32-Slot Multi-Concurrent Job Tracker ---- */

struct vcn5_tracked_bo {
    bool active;
    uint32_t handle;
    uint64_t size;
    uint64_t gpu_va;
    void *cpu_ptr;
    bool mapped_va;
    bool mapped_cpu;
};

struct vcn5_inflight_slot {
    bool active;
    uint64_t job_id;
    uint64_t kernel_seq;
};

struct garnet_vcn5_client {
    struct garnet_vcn5_transport xport;
    uint64_t conn;
    uint32_t ctx_id;
    bool has_ctx;
    bool poisoned;
    enum garnet_vcn5_fallback_reason fallback_reason;
    struct rdna4n_info info;
    struct rdna4n_video_info video;
    uint64_t va_cursor;
    uint64_t va_limit;
    uint64_t next_job_id;
    uint32_t active_bos;
    uint32_t active_jobs;
    uint64_t total_bo_allocs;
    uint64_t total_bo_frees;
    uint64_t total_submits;
    uint64_t total_retires;
    struct vcn5_tracked_bo bos[GARNET_VCN5_MAX_TRACKED_BOS];
    struct vcn5_inflight_slot jobs[GARNET_VCN5_MAX_INFLIGHT];
    pthread_mutex_t lock;
    bool lock_init;
};

static enum garnet_vcn5_status probe_on_transport(const struct garnet_vcn5_transport *xport,
                                                  uint64_t *keep_conn_out,
                                                  struct rdna4n_info *info_out,
                                                  struct rdna4n_video_info *video_out,
                                                  enum garnet_vcn5_fallback_reason *reason_out) {
    if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_NONE;
    if (keep_conn_out) *keep_conn_out = 0ull;

    if (!garnet_vcn5_native_enabled()) {
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_ENV_DISABLED;
        return GARNET_VCN5_ERR_DISABLED;
    }

    uint64_t conn = 0ull;
    if (xport->open_session(xport->user_ctx, GARNET_VCN5_SERVICE_NAME, &conn) != 0 || conn == 0ull) {
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_OPEN_FAILED;
        return GARNET_VCN5_ERR_OPEN;
    }

    uint64_t hello_out[4] = { 0, 0, 0, 0 };
    if (xport->hello(xport->user_ctx, conn, (uint64_t)GARNET_NATIVE_ABI_VERSION,
                     (uint64_t)RDNA4N_HELLO_F_MINOR, hello_out) != 0 ||
        (hello_out[0] & 0xFFFFull) != (uint64_t)GARNET_NATIVE_ABI_VERSION) {
        xport->close_session(xport->user_ctx, conn);
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_ABI_MISMATCH;
        return GARNET_VCN5_ERR_ABI_MISMATCH;
    }

    struct rdna4n_info info;
    memset(&info, 0, sizeof(info));
    if (xport->query_info(xport->user_ctx, conn, &info) != 0 ||
        info.abi_version != GARNET_NATIVE_ABI_VERSION) {
        xport->close_session(xport->user_ctx, conn);
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_ABI_MISMATCH;
        return GARNET_VCN5_ERR_ABI_MISMATCH;
    }

    const uint32_t bad_flags = RDNA4N_INFO_HUNG | RDNA4N_INFO_KILL_SWITCH | RDNA4N_INFO_VT_DENIED;
    const uint32_t req_flags = RDNA4N_CAP_VCN_UNIFIED | RDNA4N_CAP_VCN5_MULTI_SUBMIT;
    if ((info.flags & bad_flags) != 0u || (info.flags & req_flags) != req_flags) {
        xport->close_session(xport->user_ctx, conn);
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_NO_CAP_MULTI_SUBMIT;
        return GARNET_VCN5_ERR_NO_CAP;
    }

    struct rdna4n_video_info video;
    memset(&video, 0, sizeof(video));
    if (xport->query_video(xport->user_ctx, conn, &video) != 0 ||
        video.vcn_num_instances == 0u ||
        (video.vcn_flags & RDNA4N_VIDEO_MULTI_SUBMIT) == 0u) {
        xport->close_session(xport->user_ctx, conn);
        if (reason_out) *reason_out = GARNET_VCN5_FALLBACK_NO_CAP_MULTI_SUBMIT;
        return GARNET_VCN5_ERR_NO_CAP;
    }

    if (info_out) *info_out = info;
    if (video_out) *video_out = video;
    if (keep_conn_out) {
        *keep_conn_out = conn;
    } else {
        xport->close_session(xport->user_ctx, conn);
    }
    return GARNET_VCN5_OK;
}

bool garnet_vcn5_probe_available(const struct garnet_vcn5_transport *transport_opt,
                                 struct rdna4n_info *info_out,
                                 struct rdna4n_video_info *video_out,
                                 enum garnet_vcn5_fallback_reason *reason_out) {
    struct garnet_vcn5_transport xport;
    if (!resolve_transport(transport_opt, &xport)) {
        if (reason_out) {
            *reason_out = garnet_vcn5_native_enabled()
                              ? GARNET_VCN5_FALLBACK_OPEN_FAILED
                              : GARNET_VCN5_FALLBACK_ENV_DISABLED;
        }
        return false;
    }
    return probe_on_transport(&xport, NULL, info_out, video_out, reason_out) == GARNET_VCN5_OK;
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

    struct garnet_vcn5_transport xport;
    if (!resolve_transport(transport_opt, &xport)) {
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_OPEN_FAILED;
        return GARNET_VCN5_ERR_OPEN;
    }

    uint64_t conn = 0ull;
    struct rdna4n_info info;
    struct rdna4n_video_info video;
    enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
    const enum garnet_vcn5_status pst = probe_on_transport(&xport, &conn, &info, &video, &reason);
    if (pst != GARNET_VCN5_OK) {
        if (out_reason) *out_reason = reason;
        return pst;
    }

    struct rdna4n_ctx ctx_in;
    struct rdna4n_ctx ctx_out;
    memset(&ctx_in, 0, sizeof(ctx_in));
    memset(&ctx_out, 0, sizeof(ctx_out));
    ctx_in.op = RDNA4N_CTX_OP_ALLOC;
    if (xport.ctx_op(xport.user_ctx, conn, &ctx_in, &ctx_out) != 0 || ctx_out.op == 0u) {
        xport.close_session(xport.user_ctx, conn);
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_OPEN_FAILED;
        return GARNET_VCN5_ERR_OPEN;
    }

    struct garnet_vcn5_client *c = (struct garnet_vcn5_client *)calloc(1u, sizeof(*c));
    if (!c) {
        memset(&ctx_in, 0, sizeof(ctx_in));
        ctx_in.op = RDNA4N_CTX_OP_FREE;
        ctx_in.ctx_id = ctx_out.op;
        (void)xport.ctx_op(xport.user_ctx, conn, &ctx_in, &ctx_out);
        xport.close_session(xport.user_ctx, conn);
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_OPEN_FAILED;
        return GARNET_VCN5_ERR_NO_MEMORY;
    }
    if (pthread_mutex_init(&c->lock, NULL) != 0) {
        free(c);
        memset(&ctx_in, 0, sizeof(ctx_in));
        ctx_in.op = RDNA4N_CTX_OP_FREE;
        ctx_in.ctx_id = ctx_out.op;
        (void)xport.ctx_op(xport.user_ctx, conn, &ctx_in, &ctx_out);
        xport.close_session(xport.user_ctx, conn);
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_OPEN_FAILED;
        return GARNET_VCN5_ERR_NO_MEMORY;
    }

    c->lock_init = true;
    c->xport = xport;
    c->conn = conn;
    c->ctx_id = ctx_out.op;
    c->has_ctx = true;
    c->info = info;
    c->video = video;
    const uint64_t va_start = (info.va_low_first >= 0x100000ull && info.va_low_first < GARNET_VCN_USER_VA_MAX)
                                  ? align_up_u64(info.va_low_first, GARNET_VCN5_PAGE_ALIGN)
                                  : 0x0000000100000000ull;
    const uint64_t va_end = (info.va_low_last > va_start && info.va_low_last < GARNET_VCN_USER_VA_MAX)
                                ? (info.va_low_last & ~(GARNET_VCN5_PAGE_ALIGN - 1ull))
                                : (GARNET_VCN_USER_VA_MAX - GARNET_VCN5_PAGE_ALIGN);
    c->va_cursor = va_start;
    c->va_limit = va_end;
    *out_client = c;
    return GARNET_VCN5_OK;
}

static void release_tracked_bo_locked(struct garnet_vcn5_client *c, uint32_t idx) {
    if (idx >= GARNET_VCN5_MAX_TRACKED_BOS || !c->bos[idx].active) return;
    struct vcn5_tracked_bo *tb = &c->bos[idx];
    if (tb->mapped_va && tb->gpu_va != 0ull) {
        struct rdna4n_gem_va va;
        memset(&va, 0, sizeof(va));
        va.handle = tb->handle;
        va.operation = RDNA4N_VA_OP_UNMAP;
        va.va_address = tb->gpu_va;
        va.map_size = tb->size;
        (void)c->xport.gem_va(c->xport.user_ctx, c->conn, &va);
        tb->mapped_va = false;
    }
    if (tb->mapped_cpu && tb->cpu_ptr != NULL) {
        c->xport.bo_unmap(c->xport.user_ctx, c->conn, tb->handle, tb->cpu_ptr, tb->size);
        tb->mapped_cpu = false;
        tb->cpu_ptr = NULL;
    }
    if (tb->handle != 0u) {
        (void)c->xport.bo_free(c->xport.user_ctx, c->conn, tb->handle);
        tb->handle = 0u;
    }
    tb->active = false;
    if (c->active_bos > 0u) c->active_bos--;
    c->total_bo_frees++;
}

void garnet_vcn5_client_close(struct garnet_vcn5_client *client) {
    if (!client) return;
    if (client->lock_init) pthread_mutex_lock(&client->lock);

    /* Clear any remaining tracked job slots and release EVERY tracked BO (zero-leak). */
    for (uint32_t i = 0u; i < GARNET_VCN5_MAX_INFLIGHT; ++i) {
        client->jobs[i].active = false;
    }
    client->active_jobs = 0u;

    for (uint32_t i = 0u; i < GARNET_VCN5_MAX_TRACKED_BOS; ++i) {
        if (client->bos[i].active) release_tracked_bo_locked(client, i);
    }

    if (client->has_ctx && client->conn != 0ull) {
        struct rdna4n_ctx ctx_in;
        struct rdna4n_ctx ctx_out;
        memset(&ctx_in, 0, sizeof(ctx_in));
        memset(&ctx_out, 0, sizeof(ctx_out));
        ctx_in.op = RDNA4N_CTX_OP_FREE;
        ctx_in.ctx_id = client->ctx_id;
        (void)client->xport.ctx_op(client->xport.user_ctx, client->conn, &ctx_in, &ctx_out);
        client->has_ctx = false;
        client->ctx_id = 0u;
    }

    if (client->conn != 0ull) {
        client->xport.close_session(client->xport.user_ctx, client->conn);
        client->conn = 0ull;
    }

    if (client->lock_init) {
        pthread_mutex_unlock(&client->lock);
        pthread_mutex_destroy(&client->lock);
        client->lock_init = false;
    }
    free(client);
}

enum garnet_vcn5_status garnet_vcn5_bo_alloc(struct garnet_vcn5_client *client,
                                             uint64_t size, uint64_t alignment,
                                             uint64_t domains, uint64_t domain_flags,
                                             uint32_t vm_flags,
                                             struct garnet_vcn5_bo *out_bo) {
    if (!client || !out_bo || size == 0ull) return GARNET_VCN5_ERR_INVALID_ARG;
    memset(out_bo, 0, sizeof(*out_bo));

    const uint64_t eff_align = (alignment >= GARNET_VCN5_PAGE_ALIGN && (alignment & (alignment - 1ull)) == 0ull)
                                   ? alignment
                                   : GARNET_VCN5_PAGE_ALIGN;
    const uint64_t aligned_sz = align_up_u64(size, GARNET_VCN5_PAGE_ALIGN);
    if (aligned_sz < size) return GARNET_VCN5_ERR_INVALID_ARG;

    pthread_mutex_lock(&client->lock);
    if (client->poisoned || client->conn == 0ull) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_POISONED;
    }

    uint32_t slot = GARNET_VCN5_MAX_TRACKED_BOS;
    for (uint32_t i = 0u; i < GARNET_VCN5_MAX_TRACKED_BOS; ++i) {
        if (!client->bos[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == GARNET_VCN5_MAX_TRACKED_BOS) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_NO_MEMORY;
    }

    const uint64_t va_start = align_up_u64(client->va_cursor, eff_align);
    if (va_start < client->va_cursor || va_start >= client->va_limit ||
        aligned_sz > client->va_limit - va_start) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_VA_MAP;
    }

    struct rdna4n_gem_create_in cin;
    memset(&cin, 0, sizeof(cin));
    cin.bo_size = aligned_sz;
    cin.alignment = eff_align;
    cin.domains = domains ? domains : (RDNA4N_GEM_DOMAIN_GTT | RDNA4N_GEM_DOMAIN_VRAM);
    cin.domain_flags = domain_flags;

    uint64_t cout[4] = { 0, 0, 0, 0 };
    if (client->xport.bo_create(client->xport.user_ctx, client->conn, &cin, cout) != 0 ||
        cout[0] == 0ull || cout[0] >= RDNA4N_MAX_BOS) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_BO_ALLOC;
    }

    const uint32_t handle = (uint32_t)cout[0];
    const uint64_t actual_sz = (cout[1] >= aligned_sz) ? cout[1] : aligned_sz;

    void *cpu_ptr = NULL;
    if (client->xport.bo_map(client->xport.user_ctx, client->conn, handle, actual_sz, &cpu_ptr) != 0 ||
        !cpu_ptr) {
        (void)client->xport.bo_free(client->xport.user_ctx, client->conn, handle);
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_BO_ALLOC;
    }

    struct rdna4n_gem_va va;
    memset(&va, 0, sizeof(va));
    va.handle = handle;
    va.operation = RDNA4N_VA_OP_MAP;
    va.flags = vm_flags ? vm_flags : (RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE);
    va.va_address = va_start;
    va.offset_in_bo = 0ull;
    va.map_size = actual_sz;
    if (client->xport.gem_va(client->xport.user_ctx, client->conn, &va) != 0) {
        client->xport.bo_unmap(client->xport.user_ctx, client->conn, handle, cpu_ptr, actual_sz);
        (void)client->xport.bo_free(client->xport.user_ctx, client->conn, handle);
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_VA_MAP;
    }

    client->va_cursor = align_up_u64(va_start + actual_sz, GARNET_VCN5_PAGE_ALIGN);
    client->bos[slot] = (struct vcn5_tracked_bo){
        .active = true,
        .handle = handle,
        .size = actual_sz,
        .gpu_va = va_start,
        .cpu_ptr = cpu_ptr,
        .mapped_va = true,
        .mapped_cpu = true,
    };
    client->active_bos++;
    client->total_bo_allocs++;

    out_bo->handle = handle;
    out_bo->domain = (uint32_t)cout[2];
    out_bo->placement = (uint32_t)cout[3];
    out_bo->tracker_index = slot;
    out_bo->size = actual_sz;
    out_bo->gpu_va = va_start;
    out_bo->cpu_ptr = cpu_ptr;
    out_bo->mapped_va = true;
    out_bo->mapped_cpu = true;
    out_bo->active = true;

    pthread_mutex_unlock(&client->lock);
    return GARNET_VCN5_OK;
}

void garnet_vcn5_bo_free(struct garnet_vcn5_client *client, struct garnet_vcn5_bo *bo) {
    if (!client || !bo || !bo->active) return;
    pthread_mutex_lock(&client->lock);
    if (bo->tracker_index < GARNET_VCN5_MAX_TRACKED_BOS &&
        client->bos[bo->tracker_index].active &&
        client->bos[bo->tracker_index].handle == bo->handle) {
        release_tracked_bo_locked(client, bo->tracker_index);
    }
    pthread_mutex_unlock(&client->lock);
    memset(bo, 0, sizeof(*bo));
}

static void poll_retire_one_locked(struct garnet_vcn5_client *c, uint32_t idx) {
    struct vcn5_inflight_slot *s = &c->jobs[idx];
    if (!s->active) return;
    uint64_t out3[3] = { 1ull, 0ull, 0ull };
    if (c->xport.wait_seq(c->xport.user_ctx, c->conn, s->kernel_seq, 0ull, 0ull, out3) == 0 &&
        out3[0] == 0ull) {
        s->active = false;
        if (c->active_jobs > 0u) c->active_jobs--;
        c->total_retires++;
    }
}

enum garnet_vcn5_status garnet_vcn5_client_submit_ib(struct garnet_vcn5_client *client,
                                                     const struct garnet_vcn5_bo *ib_bo,
                                                     uint32_t ib_dwords,
                                                     uint64_t *out_job_id) {
    if (out_job_id) *out_job_id = 0ull;
    if (!client || !ib_bo || !ib_bo->active || !ib_bo->cpu_ptr || !out_job_id) {
        return GARNET_VCN5_ERR_INVALID_ARG;
    }
    const uint64_t ib_bytes = (uint64_t)ib_dwords * 4ull;
    if (!garnet_vcn_validate_user_ib(ib_bo->gpu_va, ib_dwords) ||
        ib_bytes > ib_bo->size ||
        !garnet_vcn_validate_rb_cmd_buf((const volatile uint32_t *)ib_bo->cpu_ptr, ib_dwords)) {
        return GARNET_VCN5_ERR_INVALID_IB;
    }

    pthread_mutex_lock(&client->lock);
    if (client->poisoned || client->conn == 0ull) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_POISONED;
    }

    uint32_t free_idx = GARNET_VCN5_MAX_INFLIGHT;
    for (uint32_t i = 0u; i < GARNET_VCN5_MAX_INFLIGHT; ++i) {
        if (!client->jobs[i].active) {
            free_idx = i;
            break;
        }
    }
    if (free_idx == GARNET_VCN5_MAX_INFLIGHT) {
        /* Try non-blocking poll to reclaim any already-retired slot. */
        for (uint32_t i = 0u; i < GARNET_VCN5_MAX_INFLIGHT; ++i) {
            poll_retire_one_locked(client, i);
            if (!client->jobs[i].active && free_idx == GARNET_VCN5_MAX_INFLIGHT) {
                free_idx = i;
            }
        }
    }
    if (free_idx == GARNET_VCN5_MAX_INFLIGHT) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_BUSY;
    }

    struct {
        struct rdna4n_cs_in hdr;
        struct rdna4n_cs_ib ib;
    } wire;
    memset(&wire, 0, sizeof(wire));
    wire.hdr.abi = GARNET_NATIVE_ABI_VERSION;
    wire.hdr.ctx_id = client->ctx_id;
    wire.hdr.num_ibs = 1u;
    wire.hdr.flags = 0u; /* VCN unified rejects RDNA4N_CS_HAS_FENCE */
    wire.ib.va_start = ib_bo->gpu_va;
    wire.ib.ib_bytes = (uint32_t)ib_bytes;
    wire.ib.ip_type = RDNA4N_HW_IP_VCN_UNIFIED;
    wire.ib.ip_instance = 0u;
    wire.ib.ring = 0u;

    uint64_t kseq = 0ull;
    const int32_t rc = client->xport.submit(client->xport.user_ctx, client->conn,
                                            &wire, (uint32_t)sizeof(wire), &kseq);
    if (rc != 0 || kseq == 0ull) {
        client->poisoned = true;
        client->fallback_reason = GARNET_VCN5_FALLBACK_SUBMIT_ERROR;
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_SUBMIT;
    }

    const uint64_t jid = ++client->next_job_id;
    client->jobs[free_idx] = (struct vcn5_inflight_slot){
        .active = true,
        .job_id = jid,
        .kernel_seq = kseq,
    };
    client->active_jobs++;
    client->total_submits++;
    *out_job_id = jid;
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
    if (client->conn == 0ull) {
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_POISONED;
    }

    uint32_t found = GARNET_VCN5_MAX_INFLIGHT;
    for (uint32_t i = 0u; i < GARNET_VCN5_MAX_INFLIGHT; ++i) {
        if (client->jobs[i].active && client->jobs[i].job_id == job_id) {
            found = i;
            break;
        }
    }
    if (found == GARNET_VCN5_MAX_INFLIGHT) {
        /* Already retired (including OOO retirement) if job_id <= next_job_id. */
        const bool already_done = (job_id <= client->next_job_id);
        if (out_done) *out_done = already_done;
        pthread_mutex_unlock(&client->lock);
        return already_done ? GARNET_VCN5_OK : GARNET_VCN5_ERR_INVALID_ARG;
    }

    const uint64_t kseq = client->jobs[found].kernel_seq;
    const uint64_t capped_timeout = (timeout_ns > RDNA4N_WAIT_CAP_NS) ? RDNA4N_WAIT_CAP_NS : timeout_ns;
    uint64_t out3[3] = { 1ull, 0ull, 0ull };
    const int32_t rc = client->xport.wait_seq(client->xport.user_ctx, client->conn,
                                              kseq, capped_timeout, 0ull, out3);
    if (rc != 0) {
        client->jobs[found].active = false;
        if (client->active_jobs > 0u) client->active_jobs--;
        client->poisoned = true;
        client->fallback_reason = GARNET_VCN5_FALLBACK_WAIT_ERROR;
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_ERR_WAIT;
    }

    if (out3[0] == 0ull) {
        /* Completed! Retire ONLY this slot (supports out-of-order retirement). */
        client->jobs[found].active = false;
        if (client->active_jobs > 0u) client->active_jobs--;
        client->total_retires++;
        if (out_done) *out_done = true;
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_OK;
    }

    /* Still busy: non-blocking poll returns OK with done=false; blocking wait returns TIMEOUT. */
    if (timeout_ns == 0ull) {
        if (out_done) *out_done = false;
        pthread_mutex_unlock(&client->lock);
        return GARNET_VCN5_OK;
    }

    client->poisoned = true;
    client->fallback_reason = GARNET_VCN5_FALLBACK_TIMEOUT;
    pthread_mutex_unlock(&client->lock);
    return GARNET_VCN5_ERR_TIMEOUT;
}

enum garnet_vcn5_status garnet_vcn5_client_flush(struct garnet_vcn5_client *client,
                                                 uint64_t timeout_ns) {
    if (!client) return GARNET_VCN5_ERR_INVALID_ARG;
    const uint64_t eff_timeout = timeout_ns ? timeout_ns : GARNET_VCN5_DEFAULT_TIMEOUT_NS;
    for (;;) {
        uint64_t next_id = 0ull;
        pthread_mutex_lock(&client->lock);
        for (uint32_t i = 0u; i < GARNET_VCN5_MAX_INFLIGHT; ++i) {
            if (client->jobs[i].active) {
                if (next_id == 0ull || client->jobs[i].job_id < next_id) {
                    next_id = client->jobs[i].job_id;
                }
            }
        }
        pthread_mutex_unlock(&client->lock);
        if (next_id == 0ull) return GARNET_VCN5_OK;
        bool done = false;
        const enum garnet_vcn5_status st = garnet_vcn5_client_wait_job(client, next_id, eff_timeout, &done);
        if (st != GARNET_VCN5_OK || !done) {
            return (st != GARNET_VCN5_OK) ? st : GARNET_VCN5_ERR_TIMEOUT;
        }
    }
}

void garnet_vcn5_client_get_stats(const struct garnet_vcn5_client *client,
                                  struct garnet_vcn5_stats *out_stats) {
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!client) return;
    struct garnet_vcn5_client *mc = (struct garnet_vcn5_client *)client;
    pthread_mutex_lock(&mc->lock);
    out_stats->active_bos = client->active_bos;
    out_stats->active_jobs = client->active_jobs;
    out_stats->vcn_instances = client->video.vcn_num_instances;
    out_stats->vcn_flags = client->video.vcn_flags;
    out_stats->total_bo_allocs = client->total_bo_allocs;
    out_stats->total_bo_frees = client->total_bo_frees;
    out_stats->total_submits = client->total_submits;
    out_stats->total_retires = client->total_retires;
    out_stats->fallback_reason = client->fallback_reason;
    pthread_mutex_unlock(&mc->lock);
}

const struct rdna4n_info *garnet_vcn5_client_info(const struct garnet_vcn5_client *client) {
    return client ? &client->info : NULL;
}

const struct rdna4n_video_info *garnet_vcn5_client_video_info(const struct garnet_vcn5_client *client) {
    return client ? &client->video : NULL;
}

/* ---- High-Level Multi-Concurrent Decode/Encode Session ---- */

struct vcn5_session_slot {
    bool active;
    bool is_encode;
    uint64_t fence_id;
    uint64_t job_id;
    struct garnet_vcn5_bo ib_bo;
    struct garnet_vcn5_bo msg_bo;      /* decode DEC_MSG */
    struct garnet_vcn5_bo table_bo;    /* decode scaling/prob table */
    struct garnet_vcn5_bo payload_bo;  /* decode bitstream OR encode input planes */
    struct garnet_vcn5_bo output_bo;   /* decode target surface OR encode bitstream */
    struct garnet_vcn5_bo feedback_bo; /* encode feedback */
    void *caller_out_buf;
    size_t caller_out_cap;
    size_t copy_bytes;
};

struct garnet_vcn5_session {
    struct garnet_vcn5_client *client;
    struct garnet_vcn5_profile_desc profile;
    uint32_t session_handle;
    uint32_t task_counter;
    uint32_t dpb_luma_pitch;
    uint32_t dpb_slot_stride;
    uint32_t dpb_chroma_off;
    uint32_t dpb_meta_off;
    uint32_t next_recon_idx;
    bool has_prior_enc_key;
    uint32_t last_enc_recon_idx;
    bool session_created_on_hw;
    struct garnet_vcn5_bo ctx_bo;      /* session_ctx (128 KiB) + codec_ctx (decode) */
    struct garnet_vcn5_bo dpb_bo;      /* shared DPB backing for decode/encode */
    struct garnet_vcn5_bo ctrl_ib_bo;  /* session create/destroy IB */
    struct garnet_vcn5_bo ctrl_msg_bo; /* decode session create/destroy MSG */
    struct vcn5_session_slot slots[GARNET_VCN5_MAX_INFLIGHT];
    uint64_t next_fence_id;
    pthread_mutex_t lock;
    bool lock_init;
};

static void free_session_slot_bos(struct garnet_vcn5_client *client, struct vcn5_session_slot *s) {
    garnet_vcn5_bo_free(client, &s->ib_bo);
    garnet_vcn5_bo_free(client, &s->msg_bo);
    garnet_vcn5_bo_free(client, &s->table_bo);
    garnet_vcn5_bo_free(client, &s->payload_bo);
    garnet_vcn5_bo_free(client, &s->output_bo);
    garnet_vcn5_bo_free(client, &s->feedback_bo);
    memset(s, 0, sizeof(*s));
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
    enum garnet_vcn5_status st = garnet_vcn5_client_open(transport_opt, &client, &reason);
    if (st != GARNET_VCN5_OK) {
        if (out_reason) *out_reason = reason;
        return st;
    }

    const struct rdna4n_video_info *vi = garnet_vcn5_client_video_info(client);
    if (!garnet_vcn5_profile_supported(profile, vi->vcn_flags, vi->vcn_codec_disable_mask, &reason)) {
        garnet_vcn5_client_close(client);
        if (out_reason) *out_reason = reason;
        return GARNET_VCN5_ERR_UNSUPPORTED_PROFILE;
    }

    struct garnet_vcn5_session *sess = (struct garnet_vcn5_session *)calloc(1u, sizeof(*sess));
    if (!sess) {
        garnet_vcn5_client_close(client);
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_SESSION_INIT_ERROR;
        return GARNET_VCN5_ERR_NO_MEMORY;
    }
    if (pthread_mutex_init(&sess->lock, NULL) != 0) {
        free(sess);
        garnet_vcn5_client_close(client);
        if (out_reason) *out_reason = GARNET_VCN5_FALLBACK_SESSION_INIT_ERROR;
        return GARNET_VCN5_ERR_NO_MEMORY;
    }
    sess->lock_init = true;
    sess->client = client;
    sess->profile = *profile;
    sess->session_handle = 1u;

    const uint32_t vm_rw = RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE;
    const uint32_t vm_exec = vm_rw | RDNA4N_VM_PAGE_EXECUTABLE;

    /* Allocate session context (+ contiguous codec context for decode) and DPB backing. */
    uint64_t ctx_bytes = GARNET_VCN5_SESSION_CTX_BYTES;
    if (profile->direction == GARNET_VCN5_DIR_DECODE) {
        const uint32_t dpb_slots = (profile->codec == GARNET_VCN5_CODEC_AV1) ? 9u : 17u;
        const uint32_t codec_ctx = compute_decode_context_bytes(
            profile->codec, profile->width, profile->height, profile->bit_depth, dpb_slots);
        ctx_bytes += align_up_u64(codec_ctx, GARNET_VCN5_PAGE_ALIGN);
    }

    st = garnet_vcn5_bo_alloc(client, ctx_bytes, GARNET_VCN5_PAGE_ALIGN,
                              RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED,
                              vm_rw, &sess->ctx_bo);
    if (st != GARNET_VCN5_OK) goto fail;

    /* Allocate DPB BO (2 recon slots for encode; current + ref backing for decode). */
    const uint32_t sample_bytes = (profile->bit_depth == 10u) ? 2u : 1u;
    if (profile->direction == GARNET_VCN5_DIR_ENCODE) {
        const uint32_t aligned_w = align_up_u32(profile->width, 64u);
        const uint32_t aligned_h = align_up_u32(profile->height, 64u);
        const uint32_t dpb_pitch = align_up_u32(aligned_w, 256u);
        const uint32_t dpb_h = (aligned_h < 256u) ? 256u : aligned_h;
        const uint32_t base_luma = align_up_u32(dpb_pitch * dpb_h, 256u);
        const uint32_t base_chroma = align_up_u32(base_luma / 2u, 256u);
        const uint32_t luma_bytes = align_up_u32(base_luma * sample_bytes, 256u);
        const uint32_t chroma_bytes = align_up_u32(base_chroma * sample_bytes, 256u);
        uint32_t meta_raw = GARNET_VCN5_ENC_META_BASE_BYTES;
        if (profile->codec == GARNET_VCN5_CODEC_H264) {
            meta_raw += (align_up_u32(aligned_w / 16u, 64u) / 2u) * (aligned_h / 16u);
        }
        const uint32_t meta_bytes = align_up_u32(meta_raw, 256u);
        sess->dpb_luma_pitch = dpb_pitch;
        sess->dpb_chroma_off = luma_bytes;
        sess->dpb_meta_off = luma_bytes + chroma_bytes;
        sess->dpb_slot_stride = align_up_u32(sess->dpb_meta_off + meta_bytes, 4096u);
        st = garnet_vcn5_bo_alloc(client, (uint64_t)sess->dpb_slot_stride * 2ull,
                                  GARNET_VCN5_PAGE_ALIGN, RDNA4N_GEM_DOMAIN_GTT,
                                  RDNA4N_GEM_CPU_ACCESS_REQUIRED, vm_rw, &sess->dpb_bo);
    } else {
        const uint32_t y_pitch = align_up_u32(profile->width, 256u);
        const uint32_t y_rows = align_up_u32(profile->height, 16u);
        const uint32_t uv_rows = align_up_u32((profile->height + 1u) / 2u, 8u);
        const uint32_t luma_bytes = align_up_u32(y_pitch * y_rows * sample_bytes, 256u);
        const uint32_t chroma_bytes = align_up_u32(y_pitch * uv_rows * sample_bytes, 256u);
        sess->dpb_luma_pitch = y_pitch;
        sess->dpb_chroma_off = luma_bytes;
        sess->dpb_slot_stride = align_up_u32(luma_bytes + chroma_bytes, 4096u);
        st = garnet_vcn5_bo_alloc(client, (uint64_t)sess->dpb_slot_stride,
                                  GARNET_VCN5_PAGE_ALIGN, RDNA4N_GEM_DOMAIN_GTT,
                                  RDNA4N_GEM_CPU_ACCESS_REQUIRED, vm_rw, &sess->dpb_bo);
    }
    if (st != GARNET_VCN5_OK) goto fail;

    st = garnet_vcn5_bo_alloc(client, GARNET_VCN5_PAGE_ALIGN, GARNET_VCN5_PAGE_ALIGN,
                              RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED,
                              vm_exec, &sess->ctrl_ib_bo);
    if (st != GARNET_VCN5_OK) goto fail;

    uint32_t ib_dw = 0u;
    if (profile->direction == GARNET_VCN5_DIR_DECODE) {
        st = garnet_vcn5_bo_alloc(client, GARNET_VCN5_PAGE_ALIGN, GARNET_VCN5_PAGE_ALIGN,
                                  RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED,
                                  vm_rw, &sess->ctrl_msg_bo);
        if (st != GARNET_VCN5_OK) goto fail;
        ib_dw = garnet_vcn5_build_decode_session_ib(
            (uint32_t *)sess->ctrl_ib_bo.cpu_ptr, (uint32_t)(sess->ctrl_ib_bo.size / 4u),
            (uint32_t *)sess->ctrl_msg_bo.cpu_ptr, (uint32_t)(sess->ctrl_msg_bo.size / 4u),
            false, sess->session_handle, profile->codec, profile->width, profile->height,
            sess->ctrl_msg_bo.gpu_va, sess->ctx_bo.gpu_va);
    } else {
        const uint32_t cw = align_up_u32(profile->width, 16u);
        const uint32_t ch = align_up_u32(profile->height, 16u);
        ib_dw = garnet_vcn5_build_encode_session_ib(
            (uint32_t *)sess->ctrl_ib_bo.cpu_ptr, (uint32_t)(sess->ctrl_ib_bo.size / 4u),
            false, profile->codec, cw, ch, cw - profile->width, ch - profile->height,
            sess->ctx_bo.gpu_va, ++sess->task_counter);
    }
    if (ib_dw == 0u) {
        st = GARNET_VCN5_ERR_INVALID_IB;
        goto fail;
    }

    uint64_t init_job = 0ull;
    st = garnet_vcn5_client_submit_ib(client, &sess->ctrl_ib_bo, ib_dw, &init_job);
    if (st != GARNET_VCN5_OK) goto fail;
    bool init_done = false;
    st = garnet_vcn5_client_wait_job(client, init_job, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &init_done);
    if (st != GARNET_VCN5_OK || !init_done) {
        if (st == GARNET_VCN5_OK) st = GARNET_VCN5_ERR_TIMEOUT;
        goto fail;
    }

    sess->session_created_on_hw = true;
    *out_session = sess;
    return GARNET_VCN5_OK;

fail:
    if (out_reason) {
        *out_reason = (st == GARNET_VCN5_ERR_TIMEOUT) ? GARNET_VCN5_FALLBACK_TIMEOUT
                    : (st == GARNET_VCN5_ERR_SUBMIT)  ? GARNET_VCN5_FALLBACK_SUBMIT_ERROR
                                                      : GARNET_VCN5_FALLBACK_SESSION_INIT_ERROR;
    }
    garnet_vcn5_session_close(sess);
    return st;
}

void garnet_vcn5_session_close(struct garnet_vcn5_session *session) {
    if (!session) return;
    if (session->lock_init) pthread_mutex_lock(&session->lock);

    /* Free every active per-job slot BO first. */
    for (uint32_t i = 0u; i < GARNET_VCN5_MAX_INFLIGHT; ++i) {
        if (session->slots[i].active) {
            free_session_slot_bos(session->client, &session->slots[i]);
        }
    }

    /* Best-effort VCN session destroy IB when client is healthy. */
    if (session->session_created_on_hw && session->client && !session->client->poisoned &&
        session->ctrl_ib_bo.active) {
        uint32_t ib_dw = 0u;
        if (session->profile.direction == GARNET_VCN5_DIR_DECODE && session->ctrl_msg_bo.active) {
            ib_dw = garnet_vcn5_build_decode_session_ib(
                (uint32_t *)session->ctrl_ib_bo.cpu_ptr, (uint32_t)(session->ctrl_ib_bo.size / 4u),
                (uint32_t *)session->ctrl_msg_bo.cpu_ptr, (uint32_t)(session->ctrl_msg_bo.size / 4u),
                true, session->session_handle, session->profile.codec, 0u, 0u,
                session->ctrl_msg_bo.gpu_va, session->ctx_bo.gpu_va);
        } else if (session->profile.direction == GARNET_VCN5_DIR_ENCODE) {
            ib_dw = garnet_vcn5_build_encode_session_ib(
                (uint32_t *)session->ctrl_ib_bo.cpu_ptr, (uint32_t)(session->ctrl_ib_bo.size / 4u),
                true, session->profile.codec, 0u, 0u, 0u, 0u,
                session->ctx_bo.gpu_va, ++session->task_counter);
        }
        if (ib_dw > 0u) {
            uint64_t jid = 0ull;
            if (garnet_vcn5_client_submit_ib(session->client, &session->ctrl_ib_bo, ib_dw, &jid) == GARNET_VCN5_OK) {
                bool done = false;
                (void)garnet_vcn5_client_wait_job(session->client, jid, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done);
            }
        }
    }

    garnet_vcn5_bo_free(session->client, &session->ctrl_msg_bo);
    garnet_vcn5_bo_free(session->client, &session->ctrl_ib_bo);
    garnet_vcn5_bo_free(session->client, &session->dpb_bo);
    garnet_vcn5_bo_free(session->client, &session->ctx_bo);

    struct garnet_vcn5_client *client = session->client;
    session->client = NULL;

    if (session->lock_init) {
        pthread_mutex_unlock(&session->lock);
        pthread_mutex_destroy(&session->lock);
        session->lock_init = false;
    }
    garnet_vcn5_client_close(client);
    free(session);
}

static void complete_session_slot_locked(struct garnet_vcn5_session *sess,
                                         struct vcn5_session_slot *slot,
                                         size_t *out_encoded_bytes) {
    size_t enc_bytes = 0u;
    if (slot->is_encode) {
        if (slot->feedback_bo.active && slot->feedback_bo.cpu_ptr) {
            /* VCN5 encode feedback dword[6] carries bitstream byte length (fallback to dword[0]). */
            const uint32_t *fb = (const uint32_t *)slot->feedback_bo.cpu_ptr;
            uint32_t bs_len = fb[6] ? fb[6] : fb[0];
            if (bs_len > slot->output_bo.size) bs_len = (uint32_t)slot->output_bo.size;
            enc_bytes = bs_len;
            if (slot->caller_out_buf && slot->caller_out_cap > 0u && bs_len > 0u &&
                slot->output_bo.active && slot->output_bo.cpu_ptr) {
                const size_t n = (bs_len <= slot->caller_out_cap) ? (size_t)bs_len : slot->caller_out_cap;
                memcpy(slot->caller_out_buf, slot->output_bo.cpu_ptr, n);
            }
        }
    } else if (slot->caller_out_buf && slot->copy_bytes > 0u &&
               slot->output_bo.active && slot->output_bo.cpu_ptr) {
        const size_t n = (slot->copy_bytes <= slot->caller_out_cap) ? slot->copy_bytes : slot->caller_out_cap;
        const size_t bounded = (n <= slot->output_bo.size) ? n : (size_t)slot->output_bo.size;
        memcpy(slot->caller_out_buf, slot->output_bo.cpu_ptr, bounded);
    }
    if (out_encoded_bytes) *out_encoded_bytes = enc_bytes;
    free_session_slot_bos(sess->client, slot);
}

static uint32_t acquire_session_slot_locked(struct garnet_vcn5_session *sess) {
    for (uint32_t i = 0u; i < GARNET_VCN5_MAX_INFLIGHT; ++i) {
        if (!sess->slots[i].active) return i;
    }
    /* Non-blocking sweep of completed slots so high-concurrency bursts recycle cleanly. */
    uint32_t freed = GARNET_VCN5_MAX_INFLIGHT;
    for (uint32_t i = 0u; i < GARNET_VCN5_MAX_INFLIGHT; ++i) {
        if (!sess->slots[i].active) continue;
        bool done = false;
        if (garnet_vcn5_client_wait_job(sess->client, sess->slots[i].job_id, 0ull, &done) == GARNET_VCN5_OK &&
            done) {
            complete_session_slot_locked(sess, &sess->slots[i], NULL);
            if (freed == GARNET_VCN5_MAX_INFLIGHT) freed = i;
        }
    }
    return freed;
}

enum garnet_vcn5_status garnet_vcn5_session_submit_decode(struct garnet_vcn5_session *session,
                                                          const struct garnet_vcn5_decode_job *job,
                                                          uint64_t *out_fence) {
    if (out_fence) *out_fence = 0ull;
    if (!session || !job || !out_fence || !job->bitstream ||
        job->bitstream_bytes == 0u || job->bitstream_bytes > GARNET_VCN5_MAX_BITSTREAM_BYTES ||
        session->profile.direction != GARNET_VCN5_DIR_DECODE) {
        return GARNET_VCN5_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&session->lock);
    if (!session->client || session->client->poisoned) {
        pthread_mutex_unlock(&session->lock);
        return GARNET_VCN5_ERR_POISONED;
    }

    const uint32_t sidx = acquire_session_slot_locked(session);
    if (sidx == GARNET_VCN5_MAX_INFLIGHT) {
        pthread_mutex_unlock(&session->lock);
        return GARNET_VCN5_ERR_BUSY;
    }

    struct vcn5_session_slot *slot = &session->slots[sidx];
    memset(slot, 0, sizeof(*slot));

    const uint32_t w = job->width ? job->width : session->profile.width;
    const uint32_t h = job->height ? job->height : session->profile.height;
    const uint32_t sample_bytes = (session->profile.bit_depth == 10u) ? 2u : 1u;
    const uint32_t y_pitch = job->y_pitch ? job->y_pitch : align_up_u32(w, 256u);
    const uint32_t uv_pitch = job->uv_pitch ? job->uv_pitch : ((y_pitch + 1u) / 2u);
    const uint32_t y_rows = job->av1_tier3 ? align_up_u32(h, 16u / sample_bytes) : h;
    const uint32_t uv_rows = job->av1_tier3 ? align_up_u32((h + 1u) / 2u, 8u) : ((h + 1u) / 2u);
    const uint32_t min_chroma_off = align_up_u32(y_pitch * y_rows * sample_bytes, 256u);
    const uint32_t chroma_off = (job->chroma_offset >= min_chroma_off) ? job->chroma_offset : min_chroma_off;
    const uint32_t chroma_bytes = align_up_u32(uv_pitch * 2u * uv_rows * sample_bytes, 256u);
    const uint32_t target_bytes = chroma_off + chroma_bytes;

    const uint32_t vm_rw = RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE;
    const uint32_t vm_exec = vm_rw | RDNA4N_VM_PAGE_EXECUTABLE;

    enum garnet_vcn5_status st = garnet_vcn5_bo_alloc(
        session->client, GARNET_VCN5_SLOT_IB_BYTES, GARNET_VCN5_PAGE_ALIGN,
        RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED, vm_exec, &slot->ib_bo);
    if (st == GARNET_VCN5_OK) {
        st = garnet_vcn5_bo_alloc(session->client, GARNET_VCN5_SLOT_MSG_BYTES, GARNET_VCN5_PAGE_ALIGN,
                                  RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED, vm_rw, &slot->msg_bo);
    }
    if (st == GARNET_VCN5_OK) {
        st = garnet_vcn5_bo_alloc(session->client, GARNET_VCN5_SLOT_TABLE_BYTES, GARNET_VCN5_PAGE_ALIGN,
                                  RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED, vm_rw, &slot->table_bo);
    }
    if (st == GARNET_VCN5_OK) {
        st = garnet_vcn5_bo_alloc(session->client, job->bitstream_bytes, GARNET_VCN5_PAGE_ALIGN,
                                  RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED, vm_rw, &slot->payload_bo);
    }
    if (st == GARNET_VCN5_OK) {
        st = garnet_vcn5_bo_alloc(session->client, target_bytes, GARNET_VCN5_PAGE_ALIGN,
                                  RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED, vm_rw, &slot->output_bo);
    }
    if (st != GARNET_VCN5_OK) {
        free_session_slot_bos(session->client, slot);
        pthread_mutex_unlock(&session->lock);
        return st;
    }

    memcpy(slot->payload_bo.cpu_ptr, job->bitstream, job->bitstream_bytes);
    memset(slot->table_bo.cpu_ptr, 0, (size_t)slot->table_bo.size);

    struct garnet_vcn5_decode_frame_desc fd;
    memset(&fd, 0, sizeof(fd));
    fd.codec = session->profile.codec;
    fd.session_handle = session->session_handle;
    fd.width = w;
    fd.height = h;
    fd.bit_depth = session->profile.bit_depth;
    fd.bitstream_bytes = (uint32_t)job->bitstream_bytes;
    fd.target_bytes = target_bytes;
    fd.codec_ctx_bytes = (uint32_t)(session->ctx_bo.size - GARNET_VCN5_SESSION_CTX_BYTES);
    fd.y_pitch = y_pitch;
    fd.uv_pitch = uv_pitch;
    fd.chroma_offset = chroma_off;
    fd.dpb_array_size = (session->profile.codec == GARNET_VCN5_CODEC_AV1) ? 8u : 4u;
    fd.current_slot = job->dpb_slot % ((session->profile.codec == GARNET_VCN5_CODEC_AV1) ? 9u : 16u);
    fd.active_ref_count = 0u;
    fd.msg_va = slot->msg_bo.gpu_va;
    fd.target_va = slot->output_bo.gpu_va;
    fd.session_ctx_va = session->ctx_bo.gpu_va;
    fd.bitstream_va = slot->payload_bo.gpu_va;
    fd.codec_ctx_va = session->ctx_bo.gpu_va + GARNET_VCN5_SESSION_CTX_BYTES;
    fd.table_va = slot->table_bo.gpu_va;
    fd.dpb_current_va = session->dpb_bo.gpu_va;
    fd.av1_tier3 = job->av1_tier3 && (session->profile.codec == GARNET_VCN5_CODEC_AV1);
    fd.av1_sb_128 = job->av1_sb_128;
    fd.av1_tile_cols = job->av1_tile_cols ? job->av1_tile_cols : 1u;
    fd.av1_tile_rows = job->av1_tile_rows ? job->av1_tile_rows : 1u;
    fd.av1_tile_offset = 0u;
    fd.av1_tile_size = (uint32_t)job->bitstream_bytes;

    const uint32_t ib_dw = garnet_vcn5_build_decode_frame_ib(
        (uint32_t *)slot->ib_bo.cpu_ptr, (uint32_t)(slot->ib_bo.size / 4u),
        (uint32_t *)slot->msg_bo.cpu_ptr, (uint32_t)(slot->msg_bo.size / 4u),
        &fd);
    if (ib_dw == 0u) {
        free_session_slot_bos(session->client, slot);
        pthread_mutex_unlock(&session->lock);
        return GARNET_VCN5_ERR_INVALID_IB;
    }

    uint64_t jid = 0ull;
    st = garnet_vcn5_client_submit_ib(session->client, &slot->ib_bo, ib_dw, &jid);
    if (st != GARNET_VCN5_OK) {
        free_session_slot_bos(session->client, slot);
        pthread_mutex_unlock(&session->lock);
        return st;
    }

    const uint64_t fence = ++session->next_fence_id;
    slot->active = true;
    slot->is_encode = false;
    slot->fence_id = fence;
    slot->job_id = jid;
    slot->caller_out_buf = job->output_buf;
    slot->caller_out_cap = job->output_buf_bytes;
    slot->copy_bytes = target_bytes;

    *out_fence = fence;
    pthread_mutex_unlock(&session->lock);
    return GARNET_VCN5_OK;
}

enum garnet_vcn5_status garnet_vcn5_session_submit_encode(struct garnet_vcn5_session *session,
                                                          const struct garnet_vcn5_encode_job *job,
                                                          uint64_t *out_fence) {
    if (out_fence) *out_fence = 0ull;
    if (!session || !job || !out_fence || !job->input_luma || job->input_luma_bytes == 0u ||
        !job->input_chroma || job->input_chroma_bytes == 0u ||
        session->profile.direction != GARNET_VCN5_DIR_ENCODE) {
        return GARNET_VCN5_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&session->lock);
    if (!session->client || session->client->poisoned) {
        pthread_mutex_unlock(&session->lock);
        return GARNET_VCN5_ERR_POISONED;
    }

    const uint32_t sidx = acquire_session_slot_locked(session);
    if (sidx == GARNET_VCN5_MAX_INFLIGHT) {
        pthread_mutex_unlock(&session->lock);
        return GARNET_VCN5_ERR_BUSY;
    }

    struct vcn5_session_slot *slot = &session->slots[sidx];
    memset(slot, 0, sizeof(*slot));

    const uint32_t pic_w = session->profile.width;
    const uint32_t pic_h = session->profile.height;
    const uint32_t coded_w = align_up_u32(pic_w, 16u);
    const uint32_t coded_h = align_up_u32(pic_h, 16u);
    const uint32_t sample_bytes = (session->profile.bit_depth == 10u) ? 2u : 1u;
    const uint32_t luma_pitch = job->luma_pitch ? job->luma_pitch : align_up_u32(pic_w, 256u);
    const uint32_t chroma_pitch = job->chroma_pitch ? job->chroma_pitch : ((luma_pitch + 1u) / 2u);
    const uint32_t req_luma_bytes = luma_pitch * pic_h * sample_bytes;
    const uint32_t req_chroma_bytes = chroma_pitch * 2u * ((pic_h + 1u) / 2u) * sample_bytes;
    const uint32_t chroma_off = align_up_u32(req_luma_bytes, 256u);
    const uint64_t in_total = (uint64_t)chroma_off + (uint64_t)req_chroma_bytes;
    const uint32_t bs_size = (job->out_bitstream_capacity >= GARNET_VCN5_ENC_BS_MIN_BYTES &&
                              job->out_bitstream_capacity <= GARNET_VCN5_MAX_BITSTREAM_BYTES)
                                 ? (uint32_t)job->out_bitstream_capacity
                                 : GARNET_VCN5_ENC_BS_MIN_BYTES;

    const uint32_t vm_rw = RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE;
    const uint32_t vm_exec = vm_rw | RDNA4N_VM_PAGE_EXECUTABLE;

    enum garnet_vcn5_status st = garnet_vcn5_bo_alloc(
        session->client, GARNET_VCN5_SLOT_IB_BYTES, GARNET_VCN5_PAGE_ALIGN,
        RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED, vm_exec, &slot->ib_bo);
    if (st == GARNET_VCN5_OK) {
        st = garnet_vcn5_bo_alloc(session->client, in_total, GARNET_VCN5_PAGE_ALIGN,
                                  RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED, vm_rw, &slot->payload_bo);
    }
    if (st == GARNET_VCN5_OK) {
        st = garnet_vcn5_bo_alloc(session->client, bs_size, GARNET_VCN5_PAGE_ALIGN,
                                  RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED, vm_rw, &slot->output_bo);
    }
    if (st == GARNET_VCN5_OK) {
        st = garnet_vcn5_bo_alloc(session->client, GARNET_VCN5_SLOT_FEEDBACK_BYTES, GARNET_VCN5_PAGE_ALIGN,
                                  RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_CPU_ACCESS_REQUIRED, vm_rw, &slot->feedback_bo);
    }
    if (st != GARNET_VCN5_OK) {
        free_session_slot_bos(session->client, slot);
        pthread_mutex_unlock(&session->lock);
        return st;
    }

    const size_t copy_y = (job->input_luma_bytes <= req_luma_bytes) ? job->input_luma_bytes : (size_t)req_luma_bytes;
    const size_t copy_uv = (job->input_chroma_bytes <= req_chroma_bytes) ? job->input_chroma_bytes : (size_t)req_chroma_bytes;
    memset(slot->payload_bo.cpu_ptr, 0, (size_t)in_total);
    memcpy(slot->payload_bo.cpu_ptr, job->input_luma, copy_y);
    memcpy((uint8_t *)slot->payload_bo.cpu_ptr + chroma_off, job->input_chroma, copy_uv);
    memset(slot->feedback_bo.cpu_ptr, 0, GARNET_VCN5_ENC_FEEDBACK_BYTES);

    const bool is_idr = job->force_keyframe || !session->has_prior_enc_key;
    const uint32_t recon_idx = is_idr ? 0u : (session->last_enc_recon_idx ^ 1u);
    const uint32_t ref_l0 = session->last_enc_recon_idx;

    struct garnet_vcn5_encode_frame_desc ed;
    memset(&ed, 0, sizeof(ed));
    ed.codec = session->profile.codec;
    ed.coded_width = coded_w;
    ed.coded_height = coded_h;
    ed.pad_width = coded_w - pic_w;
    ed.pad_height = coded_h - pic_h;
    ed.bit_depth = session->profile.bit_depth;
    ed.full_range = session->profile.full_range;
    ed.pic_type = is_idr ? GARNET_VCN5_ENC_PIC_IDR : GARNET_VCN5_ENC_PIC_P;
    ed.task_id = ++session->task_counter;
    ed.allowed_max_bs = bs_size;
    ed.bs_size = bs_size;
    ed.in_luma_pitch = luma_pitch;
    ed.in_chroma_pitch = chroma_pitch;
    ed.recon_idx = recon_idx;
    ed.num_recon_slots = 2u;
    ed.ref_l0_idx = ref_l0;
    ed.session_ctx_va = session->ctx_bo.gpu_va;
    ed.in_luma_va = slot->payload_bo.gpu_va;
    ed.in_chroma_va = slot->payload_bo.gpu_va + chroma_off;
    ed.bs_va = slot->output_bo.gpu_va;
    ed.fb_va = slot->feedback_bo.gpu_va;
    ed.dpb_luma_pitch = session->dpb_luma_pitch;
    for (uint32_t i = 0u; i < 2u; ++i) {
        const uint64_t base = session->dpb_bo.gpu_va + (uint64_t)i * (uint64_t)session->dpb_slot_stride;
        ed.dpb_luma_va[i] = base;
        ed.dpb_chroma_va[i] = base + session->dpb_chroma_off;
        ed.dpb_meta_va[i] = base + session->dpb_meta_off;
    }

    const uint32_t ib_dw = garnet_vcn5_build_encode_frame_ib(
        (uint32_t *)slot->ib_bo.cpu_ptr, (uint32_t)(slot->ib_bo.size / 4u), &ed);
    if (ib_dw == 0u) {
        free_session_slot_bos(session->client, slot);
        pthread_mutex_unlock(&session->lock);
        return GARNET_VCN5_ERR_INVALID_IB;
    }

    uint64_t jid = 0ull;
    st = garnet_vcn5_client_submit_ib(session->client, &slot->ib_bo, ib_dw, &jid);
    if (st != GARNET_VCN5_OK) {
        free_session_slot_bos(session->client, slot);
        pthread_mutex_unlock(&session->lock);
        return st;
    }

    const uint64_t fence = ++session->next_fence_id;
    slot->active = true;
    slot->is_encode = true;
    slot->fence_id = fence;
    slot->job_id = jid;
    slot->caller_out_buf = job->out_bitstream;
    slot->caller_out_cap = job->out_bitstream_capacity;
    slot->copy_bytes = bs_size;

    session->has_prior_enc_key = true;
    session->last_enc_recon_idx = recon_idx;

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
    uint32_t found = GARNET_VCN5_MAX_INFLIGHT;
    for (uint32_t i = 0u; i < GARNET_VCN5_MAX_INFLIGHT; ++i) {
        if (session->slots[i].active && session->slots[i].fence_id == fence) {
            found = i;
            break;
        }
    }
    if (found == GARNET_VCN5_MAX_INFLIGHT) {
        const bool already_retired = (fence <= session->next_fence_id);
        if (out_done) *out_done = already_retired;
        pthread_mutex_unlock(&session->lock);
        return already_retired ? GARNET_VCN5_OK : GARNET_VCN5_ERR_INVALID_ARG;
    }

    const uint64_t wait_ns = wait ? (timeout_ns ? timeout_ns : GARNET_VCN5_DEFAULT_TIMEOUT_NS) : 0ull;
    bool done = false;
    const enum garnet_vcn5_status st = garnet_vcn5_client_wait_job(
        session->client, session->slots[found].job_id, wait_ns, &done);
    if (st != GARNET_VCN5_OK) {
        free_session_slot_bos(session->client, &session->slots[found]);
        pthread_mutex_unlock(&session->lock);
        return st;
    }
    if (done) {
        complete_session_slot_locked(session, &session->slots[found], out_encoded_bytes);
        if (out_done) *out_done = true;
    } else if (out_done) {
        *out_done = false;
    }
    pthread_mutex_unlock(&session->lock);
    return GARNET_VCN5_OK;
}

enum garnet_vcn5_status garnet_vcn5_session_flush(struct garnet_vcn5_session *session,
                                                  uint64_t timeout_ns) {
    if (!session) return GARNET_VCN5_ERR_INVALID_ARG;
    const uint64_t eff_timeout = timeout_ns ? timeout_ns : GARNET_VCN5_DEFAULT_TIMEOUT_NS;
    for (;;) {
        uint64_t next_fence = 0ull;
        pthread_mutex_lock(&session->lock);
        for (uint32_t i = 0u; i < GARNET_VCN5_MAX_INFLIGHT; ++i) {
            if (session->slots[i].active) {
                if (next_fence == 0ull || session->slots[i].fence_id < next_fence) {
                    next_fence = session->slots[i].fence_id;
                }
            }
        }
        pthread_mutex_unlock(&session->lock);
        if (next_fence == 0ull) return GARNET_VCN5_OK;
        bool done = false;
        const enum garnet_vcn5_status st = garnet_vcn5_session_query_fence(
            session, next_fence, true, eff_timeout, &done, NULL);
        if (st != GARNET_VCN5_OK || !done) {
            return (st != GARNET_VCN5_OK) ? st : GARNET_VCN5_ERR_TIMEOUT;
        }
    }
}

void garnet_vcn5_session_get_stats(const struct garnet_vcn5_session *session,
                                   struct garnet_vcn5_stats *out_stats) {
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!session || !session->client) return;
    garnet_vcn5_client_get_stats(session->client, out_stats);
}
