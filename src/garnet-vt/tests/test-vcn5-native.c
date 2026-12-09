/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * ASan+UBSan regression suite for Direct Native VCN 5.0 client, unified-ring
 * RB_CMD / DEC_MSG / ENC_MSG packet builder, 32-slot multi-concurrent OOO fence
 * retirement, GARNET_VCN_NATIVE kill-switch, and zero-leak automatic fallback
 * to RADV Vulkan Video.
 */
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_vcn5_native.h"
#include "garnet_vcn5_abi.h"
#include "garnet_vcn5_av1_cdf.h"
#include "garnet_vt_device.h"
#include "garnet_vt_engine.h"
#include "garnet_vt_gate.h"
#include "garnet_vt_h264.h"
#include "garnet_vt_h264_encode.h"
#include "garnet_vt_h265.h"
#include "garnet_vt_h265_encode.h"
#include "garnet_vt_av1_decode.h"

/* ---------- Mock 'GRNT' ABI v2.0 Transport with Full Leak & IB Validation ---------- */

#define MOCK_MAX_BOS 512u
#define MOCK_MAX_SEQS 256u

struct mock_bo_rec {
    bool live;
    bool mapped_cpu;
    bool mapped_va;
    bool host_imported;
    uint32_t handle;
    uint64_t size;
    uint64_t gpu_va;
    uint8_t *buf;
};

struct mock_grnt {
    pthread_mutex_t lock;
    bool open_fail;
    uint32_t hello_abi_override;
    uint32_t info_abi_override;
    uint32_t info_flags;
    uint32_t video_flags;
    uint32_t video_instances;
    uint32_t codec_disable_mask;
    int32_t fail_submit_after; /* >0: fail once total_submits >= value */
    int32_t busy_submit_once;  /* >0: return kIOReturnBusy on this submit count */
    uint32_t busy_submit_burst; /* >0: return kIOReturnBusy this many consecutive submits */
    bool fail_vram_alloc;
    bool fail_host_import;
    bool fail_sdma_submit;
    bool force_sdma_timeout;
    uint32_t vram_bo_allocs;
    uint32_t gtt_bo_allocs;
    uint32_t host_import_calls;
    uint64_t last_host_import_size;
    uint32_t sdma_submits;
    uint32_t sdma_copy_packets;
    uint64_t last_sdma_src_va;
    bool force_timeout;
    bool manual_retire;
    bool block_wait_until_flag;
    _Atomic bool wait_entered;
    _Atomic bool wait_release;
    bool seq_done[MOCK_MAX_SEQS];
    bool write_mock_encode_feedback;
    bool write_mock_decode_pixels;
    uint8_t mock_luma_byte;
    uint8_t mock_chroma_byte;
    uint32_t mock_encoded_bytes;
    uint64_t va_end_override;

    uint32_t open_calls;
    uint32_t live_conns;
    uint32_t live_ctxs;
    uint32_t live_bos;
    uint32_t live_cpu_maps;
    uint32_t live_va_maps;
    uint32_t total_unmaps;
    uint32_t total_bo_frees;
    uint32_t total_submits;
    uint32_t total_waits;
    uint64_t next_seq;
    uint32_t next_bo;
    uint32_t next_ctx;
    uint32_t last_ip_type;
    uint32_t last_cs_flags;
    uint32_t last_cs_abi;
    /* Captured last decode/encode IB + msg + table snapshots for real field inspection */
    uint32_t last_ib_words[1400];
    uint32_t last_ib_dwords;
    uint8_t last_dec_msg[4096];
    uint32_t last_dec_msg_bytes;
    uint8_t last_dec_table[24576];
    uint32_t last_dec_table_bytes;
    uint8_t last_av1_hw_ctx_sample[64];
    struct mock_bo_rec bos[MOCK_MAX_BOS];
};

static void mock_grnt_init(struct mock_grnt *g) {
    memset(g, 0, sizeof(*g));
    pthread_mutex_init(&g->lock, NULL);
    g->hello_abi_override = GARNET_NATIVE_ABI_VERSION;
    g->info_abi_override = GARNET_NATIVE_ABI_VERSION;
    g->info_flags = RDNA4N_INFO_READY | RDNA4N_CAP_VCN_UNIFIED | RDNA4N_CAP_VCN5_MULTI_SUBMIT |
                    RDNA4N_INFO_VT_ENABLED;
    g->video_flags = RDNA4N_VIDEO_DPG | RDNA4N_VIDEO_DECODE | RDNA4N_VIDEO_ENCODE |
                     RDNA4N_VIDEO_MULTI_SUBMIT;
    g->video_instances = 2u;
    g->write_mock_encode_feedback = true;
    g->mock_encoded_bytes = 24u;
}

static void mock_grnt_destroy(struct mock_grnt *g) {
    for (uint32_t i = 0u; i < MOCK_MAX_BOS; ++i) {
        if (g->bos[i].buf && !g->bos[i].host_imported) {
            free(g->bos[i].buf);
        }
        g->bos[i].buf = NULL;
    }
    pthread_mutex_destroy(&g->lock);
}

static void mock_grnt_assert_no_leaks(const struct mock_grnt *g) {
    assert(g->live_conns == 0u);
    assert(g->live_ctxs == 0u);
    assert(g->live_bos == 0u);
    assert(g->live_cpu_maps == 0u);
    assert(g->live_va_maps == 0u);
}

static int32_t mg_open(void *ctx, const char *svc, uint64_t *out_conn) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(svc && strcmp(svc, "GarnetAccelerator") == 0);
    pthread_mutex_lock(&g->lock);
    g->open_calls++;
    if (g->open_fail) {
        pthread_mutex_unlock(&g->lock);
        return -1;
    }
    g->live_conns++;
    *out_conn = 0x1000ull + g->open_calls;
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static void mg_close(void *ctx, uint64_t conn) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(conn != 0ull);
    pthread_mutex_lock(&g->lock);
    assert(g->live_conns > 0u);
    g->live_conns--;
    pthread_mutex_unlock(&g->lock);
}

static int32_t mg_hello(void *ctx, uint64_t conn, uint64_t client_abi, uint64_t client_flags,
                        uint64_t out4[4]) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(conn != 0ull);
    assert(client_abi == GARNET_NATIVE_ABI_VERSION);
    assert((client_flags & ~(uint64_t)RDNA4N_HELLO_F_MINOR) == 0ull);
    pthread_mutex_lock(&g->lock);
    out4[0] = (uint64_t)g->hello_abi_override | ((uint64_t)GARNET_NATIVE_ABI_MINOR << 16);
    out4[1] = 1u;
    out4[2] = RDNA4N_MAX_IBS;
    out4[3] = 8u;
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static int32_t mg_query_info(void *ctx, uint64_t conn, struct rdna4n_info *out_info) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(conn != 0ull);
    memset(out_info, 0, sizeof(*out_info));
    pthread_mutex_lock(&g->lock);
    out_info->abi_version = g->info_abi_override;
    out_info->flags = g->info_flags;
    out_info->va_low_first = 0x100000000ull;
    out_info->va_low_last = g->va_end_override ? g->va_end_override : 0x00007FFFFFFFFFFFull;
    out_info->max_bos = RDNA4N_MAX_BOS;
    out_info->max_ibs = RDNA4N_MAX_IBS;
    out_info->reserved[2] = GARNET_NATIVE_ABI_MINOR;
    out_info->reserved[RDNA4N_INFO_R_BUDGET_FLAGS] = RDNA4N_BUDGET_VALID | RDNA4N_BUDGET_APP;
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static int32_t mg_query_video(void *ctx, uint64_t conn, struct rdna4n_video_info *out_video) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(conn != 0ull);
    memset(out_video, 0, sizeof(*out_video));
    pthread_mutex_lock(&g->lock);
    out_video->vcn_ip_version = 0x00050000u;
    out_video->vcn_num_instances = g->video_instances;
    out_video->vcn_fw_version = 0x01020304u;
    out_video->vcn_codec_disable_mask = g->codec_disable_mask;
    out_video->vcn_flags = g->video_flags;
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static int32_t mg_bo_create(void *ctx, uint64_t conn, const struct rdna4n_gem_create_in *in,
                            uint64_t out4[4]) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(conn != 0ull && in && in->bo_size > 0ull);
    pthread_mutex_lock(&g->lock);
    if ((in->domains & RDNA4N_GEM_DOMAIN_VRAM) != 0u && g->fail_vram_alloc) {
        pthread_mutex_unlock(&g->lock);
        return -12;
    }
    uint32_t slot = MOCK_MAX_BOS;
    for (uint32_t i = 0u; i < MOCK_MAX_BOS; ++i) {
        if (!g->bos[i].live) {
            slot = i;
            break;
        }
    }
    if (slot == MOCK_MAX_BOS) {
        pthread_mutex_unlock(&g->lock);
        return -1;
    }
    uint8_t *buf = (uint8_t *)calloc(1u, (size_t)in->bo_size);
    if (!buf) {
        pthread_mutex_unlock(&g->lock);
        return -1;
    }
    const uint32_t handle = ++g->next_bo;
    g->bos[slot] = (struct mock_bo_rec){
        .live = true,
        .handle = handle,
        .size = in->bo_size,
        .buf = buf,
    };
    g->live_bos++;
    const bool is_vram = (in->domains & RDNA4N_GEM_DOMAIN_VRAM) != 0u;
    if (is_vram) g->vram_bo_allocs++;
    else g->gtt_bo_allocs++;
    out4[0] = handle;
    out4[1] = in->bo_size;
    out4[2] = is_vram ? RDNA4N_GEM_DOMAIN_VRAM : RDNA4N_GEM_DOMAIN_GTT;
    out4[3] = (is_vram && (in->domain_flags & RDNA4N_GEM_NO_CPU_ACCESS))
                  ? RDNA4N_PLACED_ZEROED
                  : (RDNA4N_PLACED_CPU_MAPPABLE | RDNA4N_PLACED_ZEROED);
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static struct mock_bo_rec *mg_find_bo_locked(struct mock_grnt *g, uint32_t handle) {
    for (uint32_t i = 0u; i < MOCK_MAX_BOS; ++i) {
        if (g->bos[i].live && g->bos[i].handle == handle) return &g->bos[i];
    }
    return NULL;
}

static struct mock_bo_rec *mg_find_bo_by_va_locked(struct mock_grnt *g, uint64_t va, uint64_t bytes) {
    for (uint32_t i = 0u; i < MOCK_MAX_BOS; ++i) {
        struct mock_bo_rec *b = &g->bos[i];
        if (b->live && b->mapped_va && va >= b->gpu_va &&
            bytes <= b->size && (va - b->gpu_va) <= b->size - bytes) {
            return b;
        }
    }
    return NULL;
}

static int32_t mg_bo_map(void *ctx, uint64_t conn, uint32_t handle, uint64_t size, void **out_cpu) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(conn != 0ull);
    pthread_mutex_lock(&g->lock);
    struct mock_bo_rec *b = mg_find_bo_locked(g, handle);
    assert(b != NULL && size <= b->size && !b->mapped_cpu);
    b->mapped_cpu = true;
    g->live_cpu_maps++;
    *out_cpu = b->buf;
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static void mg_bo_unmap(void *ctx, uint64_t conn, uint32_t handle, void *cpu_ptr, uint64_t size) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    (void)size;
    assert(conn != 0ull);
    pthread_mutex_lock(&g->lock);
    struct mock_bo_rec *b = mg_find_bo_locked(g, handle);
    assert(b != NULL && b->mapped_cpu && b->buf == cpu_ptr);
    b->mapped_cpu = false;
    g->live_cpu_maps--;
    pthread_mutex_unlock(&g->lock);
}

static int32_t mg_bo_free(void *ctx, uint64_t conn, uint32_t handle) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(conn != 0ull);
    pthread_mutex_lock(&g->lock);
    struct mock_bo_rec *b = mg_find_bo_locked(g, handle);
    assert(b != NULL && !b->mapped_cpu && !b->mapped_va);
    if (!b->host_imported) free(b->buf);
    memset(b, 0, sizeof(*b));
    g->live_bos--;
    g->total_bo_frees++;
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static int32_t mg_bo_import_host(void *ctx, uint64_t conn, uint64_t host_va, uint64_t size,
                                 uint64_t vm_flags, uint64_t gpu_va, uint64_t out4[4]) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(conn != 0ull && out4 != NULL);
    pthread_mutex_lock(&g->lock);
    g->host_import_calls++;
    g->last_host_import_size = size;
    if (g->fail_host_import || host_va == 0ull || size == 0ull ||
        ((host_va | size | gpu_va) & 4095ull) != 0ull ||
        size > (uint64_t)RDNA4N_IMPORT_MAX_BO ||
        (vm_flags & RDNA4N_VM_PAGE_PRT) != 0ull) {
        pthread_mutex_unlock(&g->lock);
        return -1;
    }
    uint32_t slot = MOCK_MAX_BOS;
    for (uint32_t i = 0u; i < MOCK_MAX_BOS; ++i) {
        if (!g->bos[i].live) {
            slot = i;
            break;
        }
    }
    if (slot == MOCK_MAX_BOS) {
        pthread_mutex_unlock(&g->lock);
        return -1;
    }
    const uint32_t handle = ++g->next_bo;
    g->bos[slot] = (struct mock_bo_rec){
        .live = true,
        .mapped_cpu = false,
        .mapped_va = true,
        .host_imported = true,
        .handle = handle,
        .size = size,
        .gpu_va = gpu_va,
        .buf = (uint8_t *)(uintptr_t)host_va,
    };
    g->live_bos++;
    g->live_va_maps++;
    out4[0] = handle;
    out4[1] = size;
    out4[2] = gpu_va;
    out4[3] = RDNA4N_PLACED_HOST_IMPORT;
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static int32_t mg_sdma_submit(void *ctx, uint64_t conn, const void *sdma_buf, uint32_t sdma_bytes,
                              struct rdna4n_sdma_submit_out *out_submit) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(conn != 0ull && sdma_buf && out_submit);
    assert(sdma_bytes == sizeof(struct rdna4n_sdma_submit_in) + sizeof(struct rdna4n_cs_ib));
    struct rdna4n_sdma_submit_in hdr;
    struct rdna4n_cs_ib ib;
    memcpy(&hdr, sdma_buf, sizeof(hdr));
    memcpy(&ib, (const uint8_t *)sdma_buf + sizeof(hdr), sizeof(ib));
    assert(hdr.abi == GARNET_NATIVE_ABI_VERSION);
    assert(hdr.ctx_id != 0u && hdr.num_ibs == 1u);
    assert(ib.ip_type == RDNA4N_HW_IP_SDMA && ib.ib_bytes > 0u && (ib.ib_bytes & 3u) == 0u);

    pthread_mutex_lock(&g->lock);
    if (g->fail_sdma_submit) {
        pthread_mutex_unlock(&g->lock);
        return -5;
    }
    struct mock_bo_rec *ib_bo = mg_find_bo_by_va_locked(g, ib.va_start, ib.ib_bytes);
    assert(ib_bo != NULL);
    const uint32_t *words = (const uint32_t *)(ib_bo->buf + (ib.va_start - ib_bo->gpu_va));
    const uint32_t dw = ib.ib_bytes / 4u;
    assert((dw % 8u) == 0u);
    for (uint32_t i = 0u; i < dw; i += 8u) {
        assert(words[i] == (1u | (0u << 8) | (1u << 19))); /* SDMA v7 COPY_LINEAR CPV=1 */
        const uint32_t count = words[i + 1u] + 1u;
        assert(count > 0u && count <= 0x00400000u);
        const uint64_t src_va = ((uint64_t)words[i + 4u] << 32) | words[i + 3u];
        const uint64_t dst_va = ((uint64_t)words[i + 6u] << 32) | words[i + 5u];
        struct mock_bo_rec *sbo = mg_find_bo_by_va_locked(g, src_va, count);
        struct mock_bo_rec *dbo = mg_find_bo_by_va_locked(g, dst_va, count);
        assert(sbo != NULL && dbo != NULL);
        if (i == 0u) g->last_sdma_src_va = src_va;
        memcpy(dbo->buf + (dst_va - dbo->gpu_va), sbo->buf + (src_va - sbo->gpu_va), count);
        g->sdma_copy_packets++;
    }
    const uint64_t raw_seq = ++g->next_seq;
    g->sdma_submits++;
    if (raw_seq < MOCK_MAX_SEQS) g->seq_done[raw_seq] = true;
    memset(out_submit, 0, sizeof(*out_submit));
    out_submit->seqno = raw_seq | RDNA4N_SEQ_RING_SDMA;
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static int32_t mg_gem_va(void *ctx, uint64_t conn, const struct rdna4n_gem_va *in) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(conn != 0ull && in);
    pthread_mutex_lock(&g->lock);
    struct mock_bo_rec *b = mg_find_bo_locked(g, in->handle);
    assert(b != NULL);
    if (in->operation == RDNA4N_VA_OP_MAP) {
        assert(!b->mapped_va);
        b->mapped_va = true;
        b->gpu_va = in->va_address;
        g->live_va_maps++;
    } else if (in->operation == RDNA4N_VA_OP_UNMAP) {
        assert(b->mapped_va && b->gpu_va == in->va_address);
        b->mapped_va = false;
        b->gpu_va = 0ull;
        g->live_va_maps--;
        g->total_unmaps++;
    }
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static int32_t mg_ctx_op(void *ctx, uint64_t conn, const struct rdna4n_ctx *in, struct rdna4n_ctx *out) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(conn != 0ull && in && out);
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&g->lock);
    if (in->op == RDNA4N_CTX_OP_ALLOC) {
        /* Match kernel n1c_ctx() (garnet_session_vm.cpp:1418): ID returned in out->op, ctx_id == 0! */
        out->op = ++g->next_ctx;
        out->ctx_id = 0u;
        g->live_ctxs++;
    } else if (in->op == RDNA4N_CTX_OP_FREE) {
        assert(in->ctx_id != 0u && g->live_ctxs > 0u);
        g->live_ctxs--;
    }
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static int32_t mg_submit(void *ctx, uint64_t conn, const void *cs_buf, uint32_t cs_bytes, uint64_t *out_seq) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    assert(conn != 0ull && cs_buf && out_seq);
    assert(cs_bytes == sizeof(struct rdna4n_cs_in) + sizeof(struct rdna4n_cs_ib));
    struct rdna4n_cs_in hdr;
    struct rdna4n_cs_ib ib;
    memcpy(&hdr, cs_buf, sizeof(hdr));
    memcpy(&ib, (const uint8_t *)cs_buf + sizeof(hdr), sizeof(ib));

    /* Enforce exact kernel cs_parse() + garnet_vcn_validate_rb_cmd_buf() contract! */
    assert(hdr.abi == GARNET_NATIVE_ABI_VERSION);
    assert(hdr.ctx_id != 0u);
    assert(hdr.num_ibs == 1u);
    assert(hdr.flags == 0u);
    assert(ib.ip_type == RDNA4N_HW_IP_VCN_UNIFIED);
    assert(garnet_vcn_validate_user_ib(ib.va_start, ib.ib_bytes / 4u));

    pthread_mutex_lock(&g->lock);
    g->last_cs_abi = hdr.abi;
    g->last_cs_flags = hdr.flags;
    g->last_ip_type = ib.ip_type;

    struct mock_bo_rec *ib_bo = mg_find_bo_by_va_locked(g, ib.va_start, ib.ib_bytes);
    assert(ib_bo != NULL);
    const uint32_t *words = (const uint32_t *)(ib_bo->buf + (ib.va_start - ib_bo->gpu_va));
    assert(garnet_vcn_validate_rb_cmd_buf(words, ib.ib_bytes / 4u));
    assert(garnet_vcn5_validate_ib(words, ib.ib_bytes / 4u, 0u));

    if (g->busy_submit_burst > 0u) {
        g->busy_submit_burst--;
        pthread_mutex_unlock(&g->lock);
        return (int32_t)0xe00002d5u; /* kIOReturnBusy */
    }
    if (g->busy_submit_once > 0 && (int32_t)g->total_submits == g->busy_submit_once) {
        g->busy_submit_once = -1; /* Fire once then succeed on retry */
        pthread_mutex_unlock(&g->lock);
        return (int32_t)0xe00002d5u; /* kIOReturnBusy */
    }
    if (g->fail_submit_after > 0 && (int32_t)g->total_submits >= g->fail_submit_after) {
        pthread_mutex_unlock(&g->lock);
        return -5;
    }

    /* Snapshot last submitted IB for packet-field inspection */
    const uint32_t ib_dw = ib.ib_bytes / 4u;
    if (ib_dw <= 1400u) {
        memcpy(g->last_ib_words, words, ib_dw * 4u);
        g->last_ib_dwords = ib_dw;
    }

    /* Capture decode frame msg/table/AV1-hw-ctx and optionally paint decoded Y/UV pixels! */
    if (words[2] == GARNET_VCN5_ENGINE_DECODE && ib_dw >= 39u && words[6] != GARNET_VCN5_DEC_FLAG_SESSION_MSG) {
        const uint64_t msg_va = ((uint64_t)words[7] << 32) | words[8];
        const uint64_t tgt_va = ((uint64_t)words[11] << 32) | words[12];
        const uint64_t ctx_va = ((uint64_t)words[17] << 32) | words[18];
        const bool is_prob = (words[6] == GARNET_VCN5_DEC_FLAG_PROBABILITY ||
                              words[6] == GARNET_VCN5_DEC_FLAG_AV1_TIER3);
        const bool is_t3 = (words[6] == GARNET_VCN5_DEC_FLAG_AV1_TIER3);
        const uint32_t tbl_w = is_prob ? 23u : 27u;
        const uint64_t tbl_va = ((uint64_t)words[tbl_w] << 32) | words[tbl_w + 1u];

        struct mock_bo_rec *msg_bo = mg_find_bo_by_va_locked(g, msg_va, 40u);
        if (msg_bo) {
            const uint8_t *mptr = msg_bo->buf + (msg_va - msg_bo->gpu_va);
            uint32_t total_sz = 0u;
            memcpy(&total_sz, mptr + 4u, 4u);
            if (total_sz <= sizeof(g->last_dec_msg) && mg_find_bo_by_va_locked(g, msg_va, total_sz)) {
                memcpy(g->last_dec_msg, mptr, total_sz);
                g->last_dec_msg_bytes = total_sz;
            }
            const uint32_t dec_off = is_t3 ? 56u : 72u;
            if (g->write_mock_decode_pixels && total_sz >= dec_off + 188u) {
                const rvcn_dec_message_decode_t *dec = (const rvcn_dec_message_decode_t *)(mptr + dec_off);
                struct mock_bo_rec *tbo = mg_find_bo_by_va_locked(g, tgt_va, dec->dt_size);
                if (tbo && dec->dt_chroma_top_offset < dec->dt_size) {
                    uint8_t *tptr = tbo->buf + (tgt_va - tbo->gpu_va);
                    memset(tptr, g->mock_luma_byte, dec->dt_chroma_top_offset);
                    memset(tptr + dec->dt_chroma_top_offset, g->mock_chroma_byte,
                           dec->dt_size - dec->dt_chroma_top_offset);
                }
                if (!is_t3 && total_sz >= 428u) {
                    const rvcn_dec_message_dynamic_dpb_t2_t *dpb =
                        (const rvcn_dec_message_dynamic_dpb_t2_t *)(mptr + 260u);
                    const uint64_t curr_va = ((uint64_t)dpb->dpbCurrHi << 32) | dpb->dpbCurrLo;
                    const uint32_t dpb_sz = dpb->dpbLumaAlignedSize + dpb->dpbChromaAlignedSize;
                    struct mock_bo_rec *dbo = curr_va ? mg_find_bo_by_va_locked(g, curr_va, dpb_sz) : NULL;
                    if (dbo && dpb->dpbLumaAlignedSize < dpb_sz) {
                        /* Tier-2 256B_2D DPB bytes are tiled (distinguished from linear DT bytes so
                         * any accidental linear SDMA copy from a tiled DPB slot fails tests immediately!). */
                        const uint8_t dpb_luma = (dec->db_swizzle_mode != RDECODE_SW_MODE_LINEAR)
                            ? (uint8_t)(g->mock_luma_byte ^ 0xFFu)
                            : g->mock_luma_byte;
                        const uint8_t dpb_chroma = (dec->db_swizzle_mode != RDECODE_SW_MODE_LINEAR)
                            ? (uint8_t)(g->mock_chroma_byte ^ 0xFFu)
                            : g->mock_chroma_byte;
                        uint8_t *dptr = dbo->buf + (curr_va - dbo->gpu_va);
                        memset(dptr, dpb_luma, dpb->dpbLumaAlignedSize);
                        memset(dptr + dpb->dpbLumaAlignedSize, dpb_chroma,
                               dpb->dpbChromaAlignedSize);
                    }
                }
            }
        }
        if (tbl_va) {
            const uint32_t tbl_sz = is_prob ? 20736u : 992u;
            struct mock_bo_rec *tbo = mg_find_bo_by_va_locked(g, tbl_va, tbl_sz);
            if (tbo) {
                memcpy(g->last_dec_table, tbo->buf + (tbl_va - tbo->gpu_va), tbl_sz);
                g->last_dec_table_bytes = tbl_sz;
            }
        }
        if (is_prob && ctx_va) {
            struct mock_bo_rec *cbo = mg_find_bo_by_va_locked(g, ctx_va, 64u);
            if (cbo) memcpy(g->last_av1_hw_ctx_sample, cbo->buf + (ctx_va - cbo->gpu_va), 64u);
        }
    }

    /* If encode frame IB (engine==2, feedback_allowed==1), populate realistic VCN 5.0 feedback:
     *   fb[1] = 1 (status ready), fb[5] = 0 (offset), fb[6] = start + bytes, fb[8] = start. */
    if (words[2] == GARNET_VCN5_ENGINE_ENCODE && ib.ib_bytes >= 15u * 4u && words[14] == 1u &&
        g->write_mock_encode_feedback) {
        uint64_t bs_va = 0ull, fb_va = 0ull;
        const uint32_t count = ib.ib_bytes / 4u;
        for (uint32_t off = 15u; off < count; ) {
            const uint32_t bytes = words[off];
            const uint32_t op = words[off + 1u];
            if (op == GARNET_VCN5_ENC_OP_BITSTREAM) {
                bs_va = ((uint64_t)words[off + 3u] << 32) | words[off + 4u];
            } else if (op == GARNET_VCN5_ENC_OP_FEEDBACK) {
                fb_va = ((uint64_t)words[off + 3u] << 32) | words[off + 4u];
            }
            off += bytes / 4u;
        }
        struct mock_bo_rec *bs_bo = bs_va ? mg_find_bo_by_va_locked(g, bs_va, g->mock_encoded_bytes) : NULL;
        struct mock_bo_rec *fb_bo = fb_va ? mg_find_bo_by_va_locked(g, fb_va, GARNET_VCN5_ENC_FEEDBACK_BYTES) : NULL;
        if (bs_bo && fb_bo) {
            uint8_t *bs_ptr = bs_bo->buf + (bs_va - bs_bo->gpu_va);
            uint32_t *fb_ptr = (uint32_t *)(fb_bo->buf + (fb_va - fb_bo->gpu_va));
            bs_ptr[0] = 0u; bs_ptr[1] = 0u; bs_ptr[2] = 0u; bs_ptr[3] = 1u; bs_ptr[4] = 0x65u;
            for (uint32_t k = 5u; k < g->mock_encoded_bytes; ++k) bs_ptr[k] = (uint8_t)(0xA0u + (k & 0x1Fu));
            memset(fb_ptr, 0, GARNET_VCN5_ENC_FEEDBACK_BYTES);
            fb_ptr[1] = 1u; /* ready status (radv_query.c:2310) */
            fb_ptr[5] = 0u; /* bitstream offset */
            fb_ptr[8] = 16u; /* start offset */
            fb_ptr[6] = 16u + g->mock_encoded_bytes; /* end offset -> written = fb[6] - fb[8] */
        }
    }

    const uint64_t raw_seq = ++g->next_seq;
    g->total_submits++;
    if (raw_seq < MOCK_MAX_SEQS) {
        g->seq_done[raw_seq] = !g->manual_retire;
    }
    *out_seq = raw_seq | RDNA4N_SEQ_RING_VCN;
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static int32_t mg_wait_seq(void *ctx, uint64_t conn, uint64_t seq, uint64_t timeout_ns,
                           uint64_t flags, uint64_t out3[3]) {
    struct mock_grnt *g = (struct mock_grnt *)ctx;
    (void)flags;
    assert(conn != 0ull);
    const bool is_sdma = (seq & RDNA4N_SEQ_RING_SDMA) != 0ull;
    const bool is_vcn = (seq & RDNA4N_SEQ_RING_VCN) != 0ull;
    assert(is_vcn || is_sdma);
    const uint64_t ring_bit = is_sdma ? RDNA4N_SEQ_RING_SDMA : RDNA4N_SEQ_RING_VCN;
    const uint64_t raw = seq & ~ring_bit;
    if (timeout_ns > 0ull && g->block_wait_until_flag) {
        atomic_store(&g->wait_entered, true);
        while (!atomic_load(&g->wait_release)) {
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }
    }
    pthread_mutex_lock(&g->lock);
    g->total_waits++;
    const bool tmo = is_sdma ? g->force_sdma_timeout : g->force_timeout;
    const bool done = !tmo && (raw < MOCK_MAX_SEQS ? g->seq_done[raw] : true);
    out3[0] = done ? 0ull : 1ull;
    out3[1] = g->next_seq | ring_bit;
    out3[2] = g->next_seq | ring_bit;
    pthread_mutex_unlock(&g->lock);
    return 0;
}

static struct garnet_vcn5_transport make_mock_transport(struct mock_grnt *g) {
    struct garnet_vcn5_transport t;
    memset(&t, 0, sizeof(t));
    t.user_ctx = g;
    t.open_session = mg_open;
    t.close_session = mg_close;
    t.hello = mg_hello;
    t.query_info = mg_query_info;
    t.query_video = mg_query_video;
    t.bo_create = mg_bo_create;
    t.bo_map = mg_bo_map;
    t.bo_unmap = mg_bo_unmap;
    t.bo_free = mg_bo_free;
    t.gem_va = mg_gem_va;
    t.ctx_op = mg_ctx_op;
    t.submit = mg_submit;
    t.wait_seq = mg_wait_seq;
    return t;
}

static struct garnet_vcn5_transport make_mock_transport_zc(struct mock_grnt *g) {
    g->info_flags |= RDNA4N_CAP_ASYNC_SDMA;
    struct garnet_vcn5_transport t = make_mock_transport(g);
    t.bo_import_host = mg_bo_import_host;
    t.sdma_submit = mg_sdma_submit;
    return t;
}

/* ---------- Minimal Mock Vulkan Video Fallback Device ---------- */

static struct {
    _Atomic uint64_t nextHandle;
    _Atomic uint32_t videoSubmits;
    _Atomic uint32_t decodeSubmits;
    _Atomic uint32_t encodeSubmits;
    _Atomic uint64_t completedTimeline;
    uint8_t encodePayload[32];
} vk;

static void mock_vk_reset(void) {
    memset(&vk, 0, sizeof(vk));
    atomic_store(&vk.nextHandle, 1000u);
    vk.encodePayload[0] = 0u; vk.encodePayload[1] = 0u; vk.encodePayload[2] = 0u; vk.encodePayload[3] = 1u;
    vk.encodePayload[4] = 0x65u;
    for (size_t i = 5u; i < sizeof(vk.encodePayload); ++i) vk.encodePayload[i] = (uint8_t)(0x50u + i);
}

static uint64_t mvk_h(void) { return atomic_fetch_add(&vk.nextHandle, 1u); }

static VKAPI_ATTR void VKAPI_CALL mvk_GetPhysicalDeviceProperties2(VkPhysicalDevice p, VkPhysicalDeviceProperties2 *props) {
    (void)p;
    for (VkBaseOutStructure *s = (VkBaseOutStructure *)props->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT) {
            ((VkPhysicalDeviceExternalMemoryHostPropertiesEXT *)s)->minImportedHostPointerAlignment = 4096u;
        }
    }
}
static VKAPI_ATTR void VKAPI_CALL mvk_GetPhysicalDeviceMemoryProperties(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties *mp) {
    (void)p;
    memset(mp, 0, sizeof(*mp));
    mp->memoryTypeCount = 1u;
    mp->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    mp->memoryHeapCount = 1u;
    mp->memoryHeaps[0].size = 256ull << 20;
}
static VKAPI_ATTR VkResult VKAPI_CALL mvk_GetPhysicalDeviceVideoCapabilitiesKHR(
    VkPhysicalDevice p, const VkVideoProfileInfoKHR *prof, VkVideoCapabilitiesKHR *caps) {
    (void)p; (void)prof;
    caps->minBitstreamBufferOffsetAlignment = 256u;
    caps->minBitstreamBufferSizeAlignment = 256u;
    caps->pictureAccessGranularity = (VkExtent2D){ 16u, 16u };
    caps->minCodedExtent = (VkExtent2D){ 64u, 64u };
    caps->maxCodedExtent = (VkExtent2D){ 4096u, 4096u };
    caps->maxDpbSlots = 17u;
    caps->maxActiveReferencePictures = 16u;
    for (VkBaseOutStructure *s = (VkBaseOutStructure *)caps->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR) {
            VkVideoEncodeCapabilitiesKHR *ec = (VkVideoEncodeCapabilitiesKHR *)s;
            ec->flags = 0u;
            ec->rateControlModes = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR |
                                   VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR |
                                   VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
            ec->maxRateControlLayers = 1u;
            ec->maxBitrate = 100000000ull;
            ec->supportedEncodeFeedbackFlags = VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR |
                                               VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR;
        } else if (s->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR) {
            VkVideoEncodeH264CapabilitiesKHR *c = (VkVideoEncodeH264CapabilitiesKHR *)s;
            c->maxLevelIdc = STD_VIDEO_H264_LEVEL_IDC_5_1;
            c->maxSliceCount = 1u;
            c->maxPPictureL0ReferenceCount = 1u;
            c->minQp = 0; c->maxQp = 51;
        } else if (s->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR) {
            VkVideoEncodeH265CapabilitiesKHR *c = (VkVideoEncodeH265CapabilitiesKHR *)s;
            c->maxLevelIdc = STD_VIDEO_H265_LEVEL_IDC_5_1;
            c->maxSliceSegmentCount = 1u;
            c->maxPPictureL0ReferenceCount = 1u;
            c->minQp = 0; c->maxQp = 51;
        }
    }
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mvk_GetPhysicalDeviceVideoFormatPropertiesKHR(
    VkPhysicalDevice p, const VkPhysicalDeviceVideoFormatInfoKHR *info, uint32_t *cnt, VkVideoFormatPropertiesKHR *out) {
    (void)p; (void)info;
    if (!out) { *cnt = 1u; return VK_SUCCESS; }
    *cnt = 1u;
    memset(&out[0], 0, sizeof(out[0]));
    out[0].sType = VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR;
    out[0].format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    out[0].imageType = VK_IMAGE_TYPE_2D;
    out[0].imageTiling = VK_IMAGE_TILING_OPTIMAL;
    out[0].imageUsageFlags = VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
                             VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR |
                             VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mvk_CreateVideoSessionKHR(VkDevice d, const VkVideoSessionCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkVideoSessionKHR *out) { (void)d; (void)ci; (void)a; *out = (VkVideoSessionKHR)(uintptr_t)mvk_h(); return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL mvk_DestroyVideoSessionKHR(VkDevice d, VkVideoSessionKHR s, const VkAllocationCallbacks *a) { (void)d; (void)s; (void)a; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_GetVideoSessionMemoryRequirementsKHR(VkDevice d, VkVideoSessionKHR s, uint32_t *cnt, VkVideoSessionMemoryRequirementsKHR *out) {
    (void)d; (void)s;
    if (!out) { *cnt = 1u; return VK_SUCCESS; }
    *cnt = 1u;
    memset(&out[0], 0, sizeof(out[0]));
    out[0].memoryBindIndex = 0u;
    out[0].memoryRequirements.size = 4096u;
    out[0].memoryRequirements.alignment = 4096u;
    out[0].memoryRequirements.memoryTypeBits = 1u;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mvk_BindVideoSessionMemoryKHR(VkDevice d, VkVideoSessionKHR s, uint32_t c, const VkBindVideoSessionMemoryInfoKHR *i) { (void)d; (void)s; (void)c; (void)i; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_CreateVideoSessionParametersKHR(VkDevice d, const VkVideoSessionParametersCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkVideoSessionParametersKHR *out) { (void)d; (void)ci; (void)a; *out = (VkVideoSessionParametersKHR)(uintptr_t)mvk_h(); return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL mvk_DestroyVideoSessionParametersKHR(VkDevice d, VkVideoSessionParametersKHR p, const VkAllocationCallbacks *a) { (void)d; (void)p; (void)a; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *out) {
    (void)d; (void)a;
    void *ptr = NULL;
    for (const VkBaseInStructure *s = (const VkBaseInStructure *)ai->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) {
            ptr = ((const VkImportMemoryHostPointerInfoEXT *)s)->pHostPointer;
        }
    }
    if (!ptr) {
        uint8_t *buf = (uint8_t *)calloc(1u, (size_t)(ai->allocationSize ? ai->allocationSize : 4096u));
        assert(buf != NULL);
        *out = (VkDeviceMemory)(uintptr_t)buf;
    } else {
        /* Tag LSB=1 for imported host memory so FreeMemory does not free caller buffer. */
        *out = (VkDeviceMemory)((uintptr_t)ptr | 1u);
    }
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mvk_FreeMemory(VkDevice d, VkDeviceMemory mem, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (!mem) return;
    if (((uintptr_t)mem & 1u) == 0u) free((void *)(uintptr_t)mem);
}
static VKAPI_ATTR VkResult VKAPI_CALL mvk_MapMemory(VkDevice d, VkDeviceMemory mem, VkDeviceSize off, VkDeviceSize sz, VkMemoryMapFlags f, void **pp) {
    (void)d; (void)sz; (void)f;
    *pp = (uint8_t *)((uintptr_t)mem & ~(uintptr_t)1u) + off;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mvk_UnmapMemory(VkDevice d, VkDeviceMemory m) { (void)d; (void)m; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_CreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *out) {
    (void)d; (void)a;
    uint64_t *sz = (uint64_t *)calloc(1u, sizeof(uint64_t));
    assert(sz != NULL);
    *sz = ci->size ? ci->size : 4096u;
    *out = (VkBuffer)(uintptr_t)sz;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mvk_DestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    free((void *)(uintptr_t)b);
}
static VKAPI_ATTR void VKAPI_CALL mvk_GetBufferMemoryRequirements(VkDevice d, VkBuffer b, VkMemoryRequirements *req) {
    (void)d;
    req->size = b ? *(const uint64_t *)(uintptr_t)b : 4096u;
    req->alignment = 4096u;
    req->memoryTypeBits = 1u;
}
static VKAPI_ATTR void VKAPI_CALL mvk_GetBufferMemoryRequirements2(VkDevice d, const VkBufferMemoryRequirementsInfo2 *info, VkMemoryRequirements2 *out) {
    mvk_GetBufferMemoryRequirements(d, info->buffer, &out->memoryRequirements);
}
static VKAPI_ATTR VkResult VKAPI_CALL mvk_BindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize o) { (void)d; (void)b; (void)m; (void)o; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_GetMemoryHostPointerPropertiesEXT(VkDevice d, VkExternalMemoryHandleTypeFlagBits t, const void *p, VkMemoryHostPointerPropertiesEXT *out) { (void)d; (void)t; (void)p; out->memoryTypeBits = 1u; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out) { (void)d; (void)ci; (void)a; *out = (VkImage)(uintptr_t)mvk_h(); return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL mvk_DestroyImage(VkDevice d, VkImage i, const VkAllocationCallbacks *a) { (void)d; (void)i; (void)a; }
static VKAPI_ATTR void VKAPI_CALL mvk_GetImageMemoryRequirements(VkDevice d, VkImage i, VkMemoryRequirements *req) { (void)d; (void)i; req->size = 4096u; req->alignment = 4096u; req->memoryTypeBits = 1u; }
static VKAPI_ATTR void VKAPI_CALL mvk_GetImageMemoryRequirements2(VkDevice d, const VkImageMemoryRequirementsInfo2 *info, VkMemoryRequirements2 *out) {
    mvk_GetImageMemoryRequirements(d, info->image, &out->memoryRequirements);
}
static VKAPI_ATTR VkResult VKAPI_CALL mvk_BindImageMemory(VkDevice d, VkImage i, VkDeviceMemory m, VkDeviceSize o) { (void)d; (void)i; (void)m; (void)o; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out) { (void)d; (void)ci; (void)a; *out = (VkImageView)(uintptr_t)mvk_h(); return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL mvk_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) { (void)d; (void)v; (void)a; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_CreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkCommandPool *out) { (void)d; (void)ci; (void)a; *out = (VkCommandPool)(uintptr_t)mvk_h(); return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL mvk_DestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) { (void)d; (void)p; (void)a; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_ResetCommandPool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags f) { (void)d; (void)p; (void)f; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_QueueWaitIdle(VkQueue q) { (void)q; return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL mvk_GetDeviceQueue(VkDevice d, uint32_t fam, uint32_t idx, VkQueue *out) { (void)d; (void)fam; (void)idx; *out = (VkQueue)(uintptr_t)0x4444u; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_GetEncodedVideoSessionParametersKHR(
    VkDevice d, const VkVideoEncodeSessionParametersGetInfoKHR *gi, VkVideoEncodeSessionParametersFeedbackInfoKHR *fb, size_t *sz, void *data) {
    (void)d; (void)gi;
    if (fb) { fb->hasOverrides = VK_FALSE; }
    static const uint8_t kParamHdr[8] = { 0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xe0, 0x1e };
    if (!data) { *sz = sizeof(kParamHdr); return VK_SUCCESS; }
    if (*sz < sizeof(kParamHdr)) return VK_INCOMPLETE;
    memcpy(data, kParamHdr, sizeof(kParamHdr));
    *sz = sizeof(kParamHdr);
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mvk_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out) { (void)d; for (uint32_t i = 0u; i < ai->commandBufferCount; ++i) out[i] = (VkCommandBuffer)(uintptr_t)mvk_h(); return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f) { (void)cb; (void)f; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) { (void)cb; (void)bi; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_EndCommandBuffer(VkCommandBuffer cb) { (void)cb; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_CreateSemaphore(VkDevice d, const VkSemaphoreCreateInfo *ci, const VkAllocationCallbacks *a, VkSemaphore *out) { (void)d; (void)ci; (void)a; *out = (VkSemaphore)(uintptr_t)mvk_h(); return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL mvk_DestroySemaphore(VkDevice d, VkSemaphore s, const VkAllocationCallbacks *a) { (void)d; (void)s; (void)a; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_WaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo *wi, uint64_t t) { (void)d; (void)wi; (void)t; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_GetSemaphoreCounterValue(VkDevice d, VkSemaphore s, uint64_t *val) { (void)d; (void)s; *val = atomic_load(&vk.completedTimeline); return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_CreateQueryPool(VkDevice d, const VkQueryPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkQueryPool *out) { (void)d; (void)ci; (void)a; *out = (VkQueryPool)(uintptr_t)mvk_h(); return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL mvk_DestroyQueryPool(VkDevice d, VkQueryPool q, const VkAllocationCallbacks *a) { (void)d; (void)q; (void)a; }
static VKAPI_ATTR void VKAPI_CALL mvk_ResetQueryPool(VkDevice d, VkQueryPool q, uint32_t f, uint32_t c) { (void)d; (void)q; (void)f; (void)c; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_GetQueryPoolResults(VkDevice d, VkQueryPool q, uint32_t f, uint32_t c, size_t sz, void *data, VkDeviceSize stride, VkQueryResultFlags fl) {
    (void)d; (void)q; (void)f; (void)c; (void)sz; (void)stride; (void)fl;
    uint32_t *u = (uint32_t *)data;
    u[0] = 0u; u[1] = (uint32_t)sizeof(vk.encodePayload); u[2] = VK_QUERY_RESULT_STATUS_COMPLETE_KHR;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mvk_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *di) { (void)cb; (void)di; }
static VKAPI_ATTR void VKAPI_CALL mvk_CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t c, const VkBufferImageCopy *r) { (void)cb; (void)b; (void)i; (void)l; (void)c; (void)r; }
static VKAPI_ATTR void VKAPI_CALL mvk_CmdCopyImageToBuffer(VkCommandBuffer cb, VkImage i, VkImageLayout l, VkBuffer b, uint32_t c, const VkBufferImageCopy *r) { (void)cb; (void)i; (void)l; (void)b; (void)c; (void)r; }
static VKAPI_ATTR void VKAPI_CALL mvk_CmdBeginVideoCodingKHR(VkCommandBuffer cb, const VkVideoBeginCodingInfoKHR *bi) { (void)cb; (void)bi; }
static VKAPI_ATTR void VKAPI_CALL mvk_CmdEndVideoCodingKHR(VkCommandBuffer cb, const VkVideoEndCodingInfoKHR *ei) { (void)cb; (void)ei; }
static VKAPI_ATTR void VKAPI_CALL mvk_CmdControlVideoCodingKHR(VkCommandBuffer cb, const VkVideoCodingControlInfoKHR *ci) { (void)cb; (void)ci; }
static VKAPI_ATTR void VKAPI_CALL mvk_CmdDecodeVideoKHR(VkCommandBuffer cb, const VkVideoDecodeInfoKHR *di) { (void)cb; (void)di; atomic_fetch_add(&vk.decodeSubmits, 1u); }
static VKAPI_ATTR void VKAPI_CALL mvk_CmdEncodeVideoKHR(VkCommandBuffer cb, const VkVideoEncodeInfoKHR *ei) { (void)cb; (void)ei; atomic_fetch_add(&vk.encodeSubmits, 1u); }
static VKAPI_ATTR void VKAPI_CALL mvk_CmdBeginQuery(VkCommandBuffer cb, VkQueryPool q, uint32_t i, VkQueryControlFlags f) { (void)cb; (void)q; (void)i; (void)f; }
static VKAPI_ATTR void VKAPI_CALL mvk_CmdEndQuery(VkCommandBuffer cb, VkQueryPool q, uint32_t i) { (void)cb; (void)q; (void)i; }
static VKAPI_ATTR VkResult VKAPI_CALL mvk_QueueSubmit(VkQueue q, uint32_t cnt, const VkSubmitInfo *submits, VkFence f) {
    (void)q; (void)f;
    atomic_fetch_add(&vk.videoSubmits, 1u);
    for (uint32_t i = 0u; i < cnt; ++i) {
        for (const VkBaseInStructure *s = (const VkBaseInStructure *)submits[i].pNext; s; s = s->pNext) {
            if (s->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
                const VkTimelineSemaphoreSubmitInfo *ts = (const VkTimelineSemaphoreSubmitInfo *)s;
                for (uint32_t k = 0u; k < ts->signalSemaphoreValueCount; ++k) {
                    const uint64_t v = ts->pSignalSemaphoreValues[k];
                    uint64_t cur = atomic_load(&vk.completedTimeline);
                    while (v > cur && !atomic_compare_exchange_weak(&vk.completedTimeline, &cur, v)) {}
                }
            }
        }
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mvk_GetInstanceProcAddr(VkInstance inst, const char *name) {
    (void)inst;
    if (!strcmp(name, "vkGetPhysicalDeviceProperties2")) return (PFN_vkVoidFunction)mvk_GetPhysicalDeviceProperties2;
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties")) return (PFN_vkVoidFunction)mvk_GetPhysicalDeviceMemoryProperties;
    if (!strcmp(name, "vkGetPhysicalDeviceVideoCapabilitiesKHR")) return (PFN_vkVoidFunction)mvk_GetPhysicalDeviceVideoCapabilitiesKHR;
    if (!strcmp(name, "vkGetPhysicalDeviceVideoFormatPropertiesKHR")) return (PFN_vkVoidFunction)mvk_GetPhysicalDeviceVideoFormatPropertiesKHR;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mvk_GetDeviceProcAddr(VkDevice dev, const char *name) {
    (void)dev;
    if (!strcmp(name, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)mvk_GetDeviceQueue;
    if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)mvk_QueueSubmit;
    if (!strcmp(name, "vkQueueWaitIdle")) return (PFN_vkVoidFunction)mvk_QueueWaitIdle;
    if (!strcmp(name, "vkCreateVideoSessionKHR")) return (PFN_vkVoidFunction)mvk_CreateVideoSessionKHR;
    if (!strcmp(name, "vkDestroyVideoSessionKHR")) return (PFN_vkVoidFunction)mvk_DestroyVideoSessionKHR;
    if (!strcmp(name, "vkGetVideoSessionMemoryRequirementsKHR")) return (PFN_vkVoidFunction)mvk_GetVideoSessionMemoryRequirementsKHR;
    if (!strcmp(name, "vkBindVideoSessionMemoryKHR")) return (PFN_vkVoidFunction)mvk_BindVideoSessionMemoryKHR;
    if (!strcmp(name, "vkCreateVideoSessionParametersKHR")) return (PFN_vkVoidFunction)mvk_CreateVideoSessionParametersKHR;
    if (!strcmp(name, "vkDestroyVideoSessionParametersKHR")) return (PFN_vkVoidFunction)mvk_DestroyVideoSessionParametersKHR;
    if (!strcmp(name, "vkGetEncodedVideoSessionParametersKHR")) return (PFN_vkVoidFunction)mvk_GetEncodedVideoSessionParametersKHR;
    if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)mvk_AllocateMemory;
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)mvk_FreeMemory;
    if (!strcmp(name, "vkMapMemory")) return (PFN_vkVoidFunction)mvk_MapMemory;
    if (!strcmp(name, "vkUnmapMemory")) return (PFN_vkVoidFunction)mvk_UnmapMemory;
    if (!strcmp(name, "vkCreateBuffer")) return (PFN_vkVoidFunction)mvk_CreateBuffer;
    if (!strcmp(name, "vkDestroyBuffer")) return (PFN_vkVoidFunction)mvk_DestroyBuffer;
    if (!strcmp(name, "vkGetBufferMemoryRequirements")) return (PFN_vkVoidFunction)mvk_GetBufferMemoryRequirements;
    if (!strcmp(name, "vkGetBufferMemoryRequirements2")) return (PFN_vkVoidFunction)mvk_GetBufferMemoryRequirements2;
    if (!strcmp(name, "vkBindBufferMemory")) return (PFN_vkVoidFunction)mvk_BindBufferMemory;
    if (!strcmp(name, "vkGetMemoryHostPointerPropertiesEXT")) return (PFN_vkVoidFunction)mvk_GetMemoryHostPointerPropertiesEXT;
    if (!strcmp(name, "vkCreateImage")) return (PFN_vkVoidFunction)mvk_CreateImage;
    if (!strcmp(name, "vkDestroyImage")) return (PFN_vkVoidFunction)mvk_DestroyImage;
    if (!strcmp(name, "vkGetImageMemoryRequirements")) return (PFN_vkVoidFunction)mvk_GetImageMemoryRequirements;
    if (!strcmp(name, "vkGetImageMemoryRequirements2")) return (PFN_vkVoidFunction)mvk_GetImageMemoryRequirements2;
    if (!strcmp(name, "vkBindImageMemory")) return (PFN_vkVoidFunction)mvk_BindImageMemory;
    if (!strcmp(name, "vkCreateImageView")) return (PFN_vkVoidFunction)mvk_CreateImageView;
    if (!strcmp(name, "vkDestroyImageView")) return (PFN_vkVoidFunction)mvk_DestroyImageView;
    if (!strcmp(name, "vkCreateCommandPool")) return (PFN_vkVoidFunction)mvk_CreateCommandPool;
    if (!strcmp(name, "vkDestroyCommandPool")) return (PFN_vkVoidFunction)mvk_DestroyCommandPool;
    if (!strcmp(name, "vkResetCommandPool")) return (PFN_vkVoidFunction)mvk_ResetCommandPool;
    if (!strcmp(name, "vkAllocateCommandBuffers")) return (PFN_vkVoidFunction)mvk_AllocateCommandBuffers;
    if (!strcmp(name, "vkResetCommandBuffer")) return (PFN_vkVoidFunction)mvk_ResetCommandBuffer;
    if (!strcmp(name, "vkBeginCommandBuffer")) return (PFN_vkVoidFunction)mvk_BeginCommandBuffer;
    if (!strcmp(name, "vkEndCommandBuffer")) return (PFN_vkVoidFunction)mvk_EndCommandBuffer;
    if (!strcmp(name, "vkCreateSemaphore")) return (PFN_vkVoidFunction)mvk_CreateSemaphore;
    if (!strcmp(name, "vkDestroySemaphore")) return (PFN_vkVoidFunction)mvk_DestroySemaphore;
    if (!strcmp(name, "vkWaitSemaphores")) return (PFN_vkVoidFunction)mvk_WaitSemaphores;
    if (!strcmp(name, "vkGetSemaphoreCounterValue")) return (PFN_vkVoidFunction)mvk_GetSemaphoreCounterValue;
    if (!strcmp(name, "vkCreateQueryPool")) return (PFN_vkVoidFunction)mvk_CreateQueryPool;
    if (!strcmp(name, "vkDestroyQueryPool")) return (PFN_vkVoidFunction)mvk_DestroyQueryPool;
    if (!strcmp(name, "vkResetQueryPool")) return (PFN_vkVoidFunction)mvk_ResetQueryPool;
    if (!strcmp(name, "vkGetQueryPoolResults")) return (PFN_vkVoidFunction)mvk_GetQueryPoolResults;
    if (!strcmp(name, "vkCmdPipelineBarrier2")) return (PFN_vkVoidFunction)mvk_CmdPipelineBarrier2;
    if (!strcmp(name, "vkCmdCopyBufferToImage")) return (PFN_vkVoidFunction)mvk_CmdCopyBufferToImage;
    if (!strcmp(name, "vkCmdCopyImageToBuffer")) return (PFN_vkVoidFunction)mvk_CmdCopyImageToBuffer;
    if (!strcmp(name, "vkCmdBeginVideoCodingKHR")) return (PFN_vkVoidFunction)mvk_CmdBeginVideoCodingKHR;
    if (!strcmp(name, "vkCmdEndVideoCodingKHR")) return (PFN_vkVoidFunction)mvk_CmdEndVideoCodingKHR;
    if (!strcmp(name, "vkCmdControlVideoCodingKHR")) return (PFN_vkVoidFunction)mvk_CmdControlVideoCodingKHR;
    if (!strcmp(name, "vkCmdDecodeVideoKHR")) return (PFN_vkVoidFunction)mvk_CmdDecodeVideoKHR;
    if (!strcmp(name, "vkCmdEncodeVideoKHR")) return (PFN_vkVoidFunction)mvk_CmdEncodeVideoKHR;
    if (!strcmp(name, "vkCmdBeginQuery")) return (PFN_vkVoidFunction)mvk_CmdBeginQuery;
    if (!strcmp(name, "vkCmdEndQuery")) return (PFN_vkVoidFunction)mvk_CmdEndQuery;
    return NULL;
}

static struct garnet_vt_device make_mock_vk_device(void) {
    struct garnet_vt_device dev;
    memset(&dev, 0, sizeof(dev));
    dev.handles.instance = (VkInstance)(uintptr_t)0x1111u;
    dev.handles.physicalDevice = (VkPhysicalDevice)(uintptr_t)0x2222u;
    dev.handles.device = (VkDevice)(uintptr_t)0x3333u;
    dev.handles.videoQueue = (VkQueue)(uintptr_t)0x4444u;
    dev.handles.graphicsQueue = (VkQueue)(uintptr_t)0x5555u;
    dev.handles.videoFamily = 1u;
    dev.handles.graphicsFamily = 0u;
    dev.handles.getInstanceProcAddr = mvk_GetInstanceProcAddr;
    dev.handles.getDeviceProcAddr = mvk_GetDeviceProcAddr;
    dev.handles.submit = mvk_QueueSubmit;
    dev.rawSubmit = mvk_QueueSubmit;
    return dev;
}

/* Valid H.264 High 320x180 SPS, PPS, and IDR slice NALs (no start codes on SPS/PPS). */
static const uint8_t kH264Sps[] = {
    0x67, 0x64, 0x00, 0x0d, 0xac, 0xd9, 0x41, 0x41, 0x9f, 0x9f, 0x01, 0x10, 0x00,
    0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x42, 0x99, 0x60
};
static const uint8_t kH264Pps[] = {
    0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0
};
static const uint8_t kH264IdrAnnexB[] = {
    0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x27, 0xff, 0xfe, 0xf5,
    0xb1, 0x7c, 0x0a, 0x6a, 0xe9, 0xea, 0x8a, 0x0c, 0xe8, 0x32, 0x2e, 0xe1,
    0x97, 0x24, 0xc9, 0xae, 0xb6, 0x22, 0xe2, 0x6d, 0x00, 0xc0, 0x00, 0x45,
    0xc7, 0x37, 0x2a, 0x58, 0xa1, 0x9a, 0x85, 0x36, 0xa8, 0x05, 0xc4, 0x00,
    0x00, 0xc5, 0x8a, 0xe0, 0x09, 0x5c, 0x16, 0x52, 0x08, 0x0e, 0xc9
};

/* ---------- Bitstream Helpers for Real AV1 / HEVC Test Vectors ---------- */

struct test_bw {
    uint8_t data[256];
    size_t bits;
};

static void tbw_put(struct test_bw *w, uint32_t value, unsigned count) {
    assert(w->bits + count <= sizeof(w->data) * 8u);
    for (unsigned i = 0u; i < count; ++i) {
        const unsigned bit = (value >> (count - 1u - i)) & 1u;
        const size_t pos = w->bits++;
        if (bit) w->data[pos >> 3] |= (uint8_t)(1u << (7u - (pos & 7u)));
    }
}

static void tbw_rbsp_trailing(struct test_bw *w) {
    tbw_put(w, 1u, 1u);
    while (w->bits & 7u) tbw_put(w, 0u, 1u);
}

static size_t test_build_av1_seq_obu(uint8_t *out, size_t cap, uint32_t width, uint32_t height,
                                     bool bit10, uint8_t *payload_out, size_t *payload_len_out) {
    struct test_bw w = {0};
    tbw_put(&w, 0u, 3u); /* Main profile */
    tbw_put(&w, 0u, 1u); /* still_picture */
    tbw_put(&w, 0u, 1u); /* reduced_still_picture_header */
    tbw_put(&w, 0u, 1u); /* timing_info_present_flag */
    tbw_put(&w, 0u, 1u); /* initial_display_delay_present_flag */
    tbw_put(&w, 0u, 5u); /* operating_points_cnt_minus_1 */
    tbw_put(&w, 0u, 12u); /* operating_point_idc[0] */
    tbw_put(&w, 8u, 5u); /* seq_level_idx = 4.0 */
    tbw_put(&w, 0u, 1u); /* seq_tier = 0 */
    tbw_put(&w, 13u, 4u); /* frame_width_bits_minus_1 = 13 */
    tbw_put(&w, 12u, 4u); /* frame_height_bits_minus_1 = 12 */
    tbw_put(&w, width - 1u, 14u);
    tbw_put(&w, height - 1u, 13u);
    tbw_put(&w, 0u, 1u); /* frame_id_numbers_present_flag */
    tbw_put(&w, 0u, 1u); /* use_128x128_superblock */
    tbw_put(&w, 0u, 1u); /* enable_filter_intra */
    tbw_put(&w, 0u, 1u); /* enable_intra_edge_filter */
    tbw_put(&w, 0u, 1u); /* enable_interintra_compound */
    tbw_put(&w, 0u, 1u); /* enable_masked_compound */
    tbw_put(&w, 0u, 1u); /* enable_warped_motion */
    tbw_put(&w, 0u, 1u); /* enable_dual_filter */
    tbw_put(&w, 1u, 1u); /* enable_order_hint */
    tbw_put(&w, 0u, 1u); /* enable_jnt_comp */
    tbw_put(&w, 0u, 1u); /* enable_ref_frame_mvs */
    tbw_put(&w, 1u, 1u); /* seq_choose_screen_content_tools */
    tbw_put(&w, 1u, 1u); /* seq_choose_integer_mv */
    tbw_put(&w, 7u, 3u); /* order_hint_bits_minus_1 = 7 */
    tbw_put(&w, 0u, 1u); /* enable_superres */
    tbw_put(&w, 0u, 1u); /* enable_cdef */
    tbw_put(&w, 0u, 1u); /* enable_restoration */
    tbw_put(&w, bit10 ? 1u : 0u, 1u); /* high_bitdepth */
    tbw_put(&w, 0u, 1u); /* mono_chrome */
    tbw_put(&w, 0u, 1u); /* color_description_present_flag */
    tbw_put(&w, 0u, 1u); /* color_range */
    tbw_put(&w, 0u, 2u); /* chroma_sample_position */
    tbw_put(&w, 0u, 1u); /* separate_uv_delta_q */
    tbw_put(&w, 0u, 1u); /* film_grain_params_present */
    tbw_rbsp_trailing(&w);
    const size_t pLen = w.bits / 8u;
    assert(pLen < 128u && pLen + 2u <= cap);
    out[0] = (1u << 3) | 0x02u; /* OBU_SEQUENCE_HEADER + has_size */
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    if (payload_out) memcpy(payload_out, w.data, pLen);
    if (payload_len_out) *payload_len_out = pLen;
    return pLen + 2u;
}

static size_t test_build_av1_frame_obu(uint8_t *out, size_t cap, bool key_frame,
                                       uint8_t order_hint, uint32_t width, uint32_t height) {
    struct test_bw w = {0};
    tbw_put(&w, 0u, 1u); /* show_existing_frame = 0 */
    tbw_put(&w, key_frame ? 0u : 1u, 2u); /* KEY or INTER */
    tbw_put(&w, 1u, 1u); /* show_frame = 1 */
    if (!key_frame) tbw_put(&w, 1u, 1u); /* error_resilient_mode = 1 */
    tbw_put(&w, 0u, 1u); /* disable_cdf_update */
    tbw_put(&w, 0u, 1u); /* allow_screen_content_tools */
    tbw_put(&w, 0u, 1u); /* frame_size_override_flag */
    tbw_put(&w, order_hint, 8u);
    if (!key_frame) {
        tbw_put(&w, 1u, 8u); /* refresh_frame_flags = 1 */
        for (int i = 0; i < 8; ++i) tbw_put(&w, 0u, 8u);
        tbw_put(&w, 0u, 1u); /* frame_refs_short_signaling */
        for (int r = 0; r < 7; ++r) tbw_put(&w, 0u, 3u);
    }
    tbw_put(&w, 0u, 1u); /* render_and_frame_size_different */
    if (!key_frame) {
        tbw_put(&w, 0u, 1u); /* allow_high_precision_mv */
        tbw_put(&w, 1u, 1u); /* is_filter_switchable */
        tbw_put(&w, 0u, 1u); /* is_motion_mode_switchable */
    }
    tbw_put(&w, 0u, 1u); /* disable_frame_end_update_cdf */
    /* tiles: uniform = 1, 1x1 */
    tbw_put(&w, 1u, 1u);
    const unsigned across = (width + 63u) / 64u, down = (height + 63u) / 64u;
    if (across > 1u) tbw_put(&w, 0u, 1u);
    if (down > 1u) tbw_put(&w, 0u, 1u);
    /* quant */
    tbw_put(&w, 100u, 8u);
    tbw_put(&w, 0u, 1u); tbw_put(&w, 0u, 1u); tbw_put(&w, 0u, 1u);
    tbw_put(&w, 0u, 1u); /* using_qmatrix */
    tbw_put(&w, 0u, 1u); /* segmentation_enabled */
    tbw_put(&w, 0u, 1u); /* delta_q_present */
    /* loop filter */
    tbw_put(&w, 0u, 6u); tbw_put(&w, 0u, 6u);
    tbw_put(&w, 0u, 3u); /* sharpness */
    tbw_put(&w, 0u, 1u); /* loop_filter_delta_enabled */
    tbw_put(&w, 0u, 1u); /* tx_mode = largest */
    if (!key_frame) tbw_put(&w, 0u, 1u); /* reference_select */
    tbw_put(&w, 0u, 1u); /* reduced_tx_set */
    if (!key_frame) {
        for (int r = 0; r < 7; ++r) tbw_put(&w, 0u, 1u); /* identity global motion */
    }
    while (w.bits & 7u) tbw_put(&w, 0u, 1u);
    /* 4 dummy tile payload bytes */
    tbw_put(&w, 0xAAu, 8u);
    tbw_put(&w, 0xBBu, 8u);
    tbw_put(&w, 0xCCu, 8u);
    tbw_put(&w, 0xDDu, 8u);
    const size_t pLen = w.bits / 8u;
    assert(pLen < 128u && pLen + 2u <= cap);
    out[0] = (6u << 3) | 0x02u; /* OBU_FRAME + has_size */
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    return pLen + 2u;
}

static size_t split_annexb_nals(const uint8_t *buf, size_t len,
                                const uint8_t *nals[4], size_t sizes[4]) {
    size_t count = 0u, i = 0u;
    while (i + 4u <= len && count < 4u) {
        if (buf[i] == 0u && buf[i + 1u] == 0u && buf[i + 2u] == 0u && buf[i + 3u] == 1u) {
            const size_t start = i + 4u;
            size_t next = start;
            while (next + 4u <= len &&
                   !(buf[next] == 0u && buf[next + 1u] == 0u && buf[next + 2u] == 0u && buf[next + 3u] == 1u)) {
                next++;
            }
            if (next + 4u > len) next = len;
            nals[count] = buf + start;
            sizes[count] = next - start;
            count++;
            i = next;
        } else {
            i++;
        }
    }
    return count;
}

/* ---------- Suite 1: Unified-Ring Packet Builder, Bounds Validation & Feedback Parser ---------- */

static void test_suite1_packet_builder_and_validator(void) {
    uint32_t ib[2048];
    uint32_t msg[1024];

    /* Common fence write IB */
    uint32_t dw = garnet_vcn5_build_common_fence_ib(ib, 2048u, 0x100000ull, 0xCAFEBABEu);
    assert(dw == 9u);
    assert(garnet_vcn_validate_rb_cmd_buf(ib, dw));
    assert(garnet_vcn5_validate_ib(ib, dw, 1u << GARNET_VCN5_ENGINE_COMMON));
    assert(!garnet_vcn5_validate_ib(ib, dw, 1u << GARNET_VCN5_ENGINE_DECODE));
    assert(garnet_vcn5_build_common_fence_ib(ib, 8u, 0x100000ull, 1u) == 0u);
    assert(garnet_vcn5_build_common_fence_ib(ib, 2048u, 0x100002ull, 1u) == 0u);

    /* Decode session create & destroy (H.264, HEVC, AV1) */
    dw = garnet_vcn5_build_decode_session_ib(ib, 2048u, msg, 1024u, false, 1u,
                                             GARNET_VCN5_CODEC_H264, 1920u, 1080u,
                                             0x10000000ull, 0x10010000ull);
    assert(dw == GARNET_VCN5_DEC_SESSION_IB_DW);
    assert(garnet_vcn_validate_rb_cmd_buf(ib, dw));
    assert(garnet_vcn5_validate_ib(ib, dw, 1u << GARNET_VCN5_ENGINE_DECODE));
    assert(ib[6] == GARNET_VCN5_DEC_FLAG_SESSION_MSG);
    assert(msg[0] == 40u && msg[1] == 56u && msg[3] == 0u && msg[10] == GARNET_VCN5_DEC_STREAM_AVC);

    dw = garnet_vcn5_build_decode_session_ib(ib, 2048u, msg, 1024u, true, 1u,
                                             GARNET_VCN5_CODEC_H264, 0u, 0u,
                                             0x10000000ull, 0x10010000ull);
    assert(dw == GARNET_VCN5_DEC_SESSION_IB_DW);
    assert(garnet_vcn_validate_rb_cmd_buf(ib, dw));
    assert(msg[1] == 24u && msg[2] == 0u && msg[3] == 2u);

    /* Reject unaligned VA and out-of-range H.264 dimensions */
    assert(garnet_vcn5_build_decode_session_ib(ib, 2048u, msg, 1024u, false, 1u,
                                               GARNET_VCN5_CODEC_H264, 4097u, 1080u,
                                               0x10000000ull, 0x10010000ull) == 0u);
    assert(garnet_vcn5_build_decode_session_ib(ib, 2048u, msg, 1024u, false, 1u,
                                               GARNET_VCN5_CODEC_HEVC, 1920u, 1080u,
                                               0x10000080ull, 0x10010000ull) == 0u);

    /* Decode frame IBs: H.264 8b, HEVC 10b, AV1 Tier-2, AV1 Tier-3 */
    struct garnet_vcn5_decode_frame_desc dd;
    memset(&dd, 0, sizeof(dd));
    dd.codec = GARNET_VCN5_CODEC_H264;
    dd.session_handle = 1u;
    dd.width = 1920u; dd.height = 1080u; dd.bit_depth = 8u;
    dd.bitstream_bytes = 4096u;
    dd.y_pitch = 2048u; dd.uv_pitch = 1024u;
    dd.chroma_offset = 2048u * 1080u;
    dd.target_bytes = dd.chroma_offset + 2048u * 540u;
    dd.codec_ctx_bytes = 16u << 20;
    dd.dpb_array_size = 4u;
    dd.msg_va = 0x10100000ull;
    dd.target_va = 0x10200000ull;
    dd.session_ctx_va = 0x10300000ull;
    dd.codec_ctx_va = dd.session_ctx_va + GARNET_VCN5_SESSION_CTX_BYTES;
    dd.bitstream_va = 0x10400000ull;
    dd.table_va = 0x10500000ull;
    dd.dpb_current_va = 0x10600000ull;
    dw = garnet_vcn5_build_decode_frame_ib(ib, 2048u, msg, 1024u, &dd);
    assert(dw == 39u && garnet_vcn_validate_rb_cmd_buf(ib, dw));
    assert(garnet_vcn5_validate_ib(ib, dw, 1u << GARNET_VCN5_ENGINE_DECODE));
    assert(msg[1] == GARNET_VCN5_DEC_MSG_AVC_BYTES && ib[6] == GARNET_VCN5_DEC_FLAG_SCALING);

    dd.codec = GARNET_VCN5_CODEC_HEVC;
    dd.bit_depth = 10u;
    dd.chroma_offset = 2048u * 1080u * 2u;
    dd.target_bytes = dd.chroma_offset + 2048u * 540u * 2u;
    dw = garnet_vcn5_build_decode_frame_ib(ib, 2048u, msg, 1024u, &dd);
    assert(dw == 39u && garnet_vcn_validate_rb_cmd_buf(ib, dw));
    assert(msg[1] == GARNET_VCN5_DEC_MSG_HEVC_BYTES);

    dd.codec = GARNET_VCN5_CODEC_AV1;
    dd.codec_ctx_bytes = GARNET_VCN5_DEC_AV1_CTX_BYTES;
    dd.av1_tile_cols = 2u; dd.av1_tile_rows = 2u;
    dw = garnet_vcn5_build_decode_frame_ib(ib, 2048u, msg, 1024u, &dd);
    assert(dw == 39u && garnet_vcn_validate_rb_cmd_buf(ib, dw));
    assert(msg[1] == GARNET_VCN5_DEC_MSG_AV1_BYTES && ib[6] == GARNET_VCN5_DEC_FLAG_PROBABILITY);

    /* AV1 Tier-3 with 2 reference slots */
    dd.av1_tier3 = true;
    dd.chroma_offset = (2048u * 1088u * 2u + 255u) & ~255u;
    dd.target_bytes = dd.chroma_offset + 2048u * 544u * 2u;
    dd.av1_t3_ref_count = 2u;
    dd.av1_t3_slots[0] = 0u; dd.av1_t3_luma_vas[0] = 0x20000000ull; dd.av1_t3_chroma_vas[0] = 0x21000000ull;
    dd.av1_t3_slots[1] = 1u; dd.av1_t3_luma_vas[1] = 0x22000000ull; dd.av1_t3_chroma_vas[1] = 0x23000000ull;
    dw = garnet_vcn5_build_decode_frame_ib(ib, 2048u, msg, 1024u, &dd);
    assert(dw == 43u + 32u && garnet_vcn_validate_rb_cmd_buf(ib, dw));
    assert(garnet_vcn5_validate_ib(ib, dw, 1u << GARNET_VCN5_ENGINE_DECODE));
    assert(msg[1] == GARNET_VCN5_DEC_MSG_AV1_T3_BYTES && ib[6] == GARNET_VCN5_DEC_FLAG_AV1_TIER3);

    /* Encode session init (now includes full RC init opcodes 0x06/0x07/0x08/0x01000004..6) & close */
    dw = garnet_vcn5_build_encode_session_ib(ib, 2048u, false, GARNET_VCN5_CODEC_H264,
                                             1920u, 1088u, 0u, 8u, 0x10300000ull, 1u);
    assert(dw > 50u && garnet_vcn_validate_rb_cmd_buf(ib, dw));
    assert(garnet_vcn5_validate_ib(ib, dw, 1u << GARNET_VCN5_ENGINE_ENCODE));

    dw = garnet_vcn5_build_encode_session_ib(ib, 2048u, true, GARNET_VCN5_CODEC_H264,
                                             1920u, 1088u, 0u, 8u, 0x10300000ull, 99u);
    assert(dw == 17u && garnet_vcn_validate_rb_cmd_buf(ib, dw));

    struct garnet_vcn5_encode_frame_desc ed;
    memset(&ed, 0, sizeof(ed));
    ed.codec = GARNET_VCN5_CODEC_H264;
    ed.coded_width = 1920u; ed.coded_height = 1088u; ed.pad_height = 8u;
    ed.bit_depth = 8u;
    ed.pic_type = GARNET_VCN5_ENC_PIC_IDR;
    ed.task_id = 2u;
    ed.qp = 26;
    ed.allowed_max_bs = 1u << 20; ed.bs_size = 1u << 20;
    ed.in_luma_pitch = 2048u; ed.in_chroma_pitch = 1024u;
    ed.recon_idx = 0u; ed.num_recon_slots = 2u;
    ed.session_ctx_va = 0x10300000ull;
    ed.in_luma_va = 0x10400000ull; ed.in_chroma_va = 0x10700000ull;
    ed.bs_va = 0x10900000ull; ed.fb_va = 0x10B00000ull;
    ed.dpb_luma_pitch = 2048u;
    for (uint32_t i = 0u; i < 2u; ++i) {
        const uint64_t b = 0x11000000ull + (uint64_t)i * 0x01000000ull;
        ed.dpb_luma_va[i] = b;
        ed.dpb_chroma_va[i] = b + 0x00400000ull;
        ed.dpb_meta_va[i] = b + 0x00600000ull;
    }
    dw = garnet_vcn5_build_encode_frame_ib(ib, 2048u, &ed);
    assert(dw > 1100u && garnet_vcn_validate_rb_cmd_buf(ib, dw));
    assert(garnet_vcn5_validate_ib(ib, dw, 1u << GARNET_VCN5_ENGINE_ENCODE));

    ed.codec = GARNET_VCN5_CODEC_HEVC;
    ed.bit_depth = 10u;
    ed.pic_type = GARNET_VCN5_ENC_PIC_P;
    ed.recon_idx = 1u; ed.ref_l0_idx = 0u;
    dw = garnet_vcn5_build_encode_frame_ib(ib, 2048u, &ed);
    assert(dw > 1050u && garnet_vcn_validate_rb_cmd_buf(ib, dw));
    assert(garnet_vcn5_validate_ib(ib, dw, 1u << GARNET_VCN5_ENGINE_ENCODE));

    /* Strict VCN 5.0 encode feedback parser: NEVER falls back to fb[0]! */
    uint32_t fb[14];
    uint32_t fb_off = 999u, fb_bytes = 999u;
    memset(fb, 0, sizeof(fb));
    fb[1] = 1u; fb[5] = 0u; fb[8] = 32u; fb[6] = 32u + 512u;
    assert(garnet_vcn5_parse_encode_feedback(fb, 4096u, &fb_off, &fb_bytes));
    assert(fb_off == 0u && fb_bytes == 512u);

    /* Reject ready flag != 1 */
    fb[1] = 0u; fb[0] = 512u;
    assert(!garnet_vcn5_parse_encode_feedback(fb, 4096u, &fb_off, &fb_bytes));
    /* Reject fb[6] <= fb[8] even if fb[0] is non-zero */
    fb[1] = 1u; fb[0] = 512u; fb[6] = 32u; fb[8] = 32u;
    assert(!garnet_vcn5_parse_encode_feedback(fb, 4096u, &fb_off, &fb_bytes));
    /* Reject out-of-bounds offset + bytes > max_bs_bytes */
    fb[1] = 1u; fb[5] = 4000u; fb[8] = 0u; fb[6] = 200u;
    assert(!garnet_vcn5_parse_encode_feedback(fb, 4096u, &fb_off, &fb_bytes));

    /* Malformed RB_CMD packets must be rejected by both validators! */
    uint32_t bad_len[8] = { 40u, GARNET_VCN5_PKT_ENGINE_INFO, 3u, 32u, 16u, 1u, 0u, 0u };
    assert(!garnet_vcn_validate_rb_cmd_buf(bad_len, 8u));
    assert(!garnet_vcn5_validate_ib(bad_len, 8u, 0u));

    uint32_t bad_align[8] = { 10u, GARNET_VCN5_PKT_ENGINE_INFO, 3u, 32u, 16u, 1u, 0u, 0u };
    assert(!garnet_vcn_validate_rb_cmd_buf(bad_align, 8u));

    uint32_t bad_op[8] = { 16u, GARNET_VCN5_PKT_ENGINE_INFO, 3u, 32u, 16u, 0xFFFFFFFFu, 0u, 0u };
    assert(!garnet_vcn_validate_rb_cmd_buf(bad_op, 8u));
    assert(!garnet_vcn5_validate_ib(bad_op, 8u, 0u));

    uint32_t bad_nested[8] = { 16u, GARNET_VCN5_PKT_ENGINE_INFO, 3u, 32u, 16u, GARNET_VCN5_PKT_ENGINE_INFO, 0u, 0u };
    assert(!garnet_vcn5_validate_ib(bad_nested, 8u, 0u));

    puts("PASS 1/10 VCN 5.0 unified-ring RB_CMD/DEC_MSG/ENC_MSG builder, bounds & strict feedback");
}

/* ---------- Suite 2: Real MIT Mesa Codec Payloads (H.264 / HEVC 10b / AV1 / Encode) ---------- */

static void test_suite2_real_mesa_codec_payloads(void) {
    unsetenv("GARNET_VCN_NATIVE");
    struct mock_grnt g;
    mock_grnt_init(&g);
    const struct garnet_vcn5_transport xport = make_mock_transport(&g);
    enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;

    /* 2a. Real H.264 decode (Annex-B AND 4-byte AVCC) -> verify rvcn_dec_message_avc_t & raster scaling */
    {
        struct garnet_vt_h264_parameters params;
        struct garnet_vt_h264_dpb dpb;
        memset(&dpb, 0, sizeof(dpb));
        const uint8_t *spsL[1] = { kH264Sps };
        const size_t spsS[1] = { sizeof(kH264Sps) };
        const uint8_t *ppsL[1] = { kH264Pps };
        const size_t ppsS[1] = { sizeof(kH264Pps) };
        assert(garnet_vt_h264_parameters_init_many(&params, spsL, spsS, 1u, ppsL, ppsS, 1u) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_H264, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        /* Annex-B submit */
        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.bitstream = kH264IdrAnnexB;
        job.bitstream_bytes = sizeof(kH264IdrAnnexB);
        job.width = 320u; job.height = 180u;
        job.h264_params = &params;
        job.h264_dpb = &dpb;
        uint64_t f1 = 0ull;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f1) == GARNET_VCN5_OK);
        bool done = false;
        assert(garnet_vcn5_session_query_fence(sess, f1, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);

        /* Inspect captured DEC_MSG header + rvcn_dec_message_avc_t + scaling table! */
        assert(g.last_dec_msg_bytes == GARNET_VCN5_DEC_MSG_AVC_BYTES);
        const rvcn_dec_message_header_t *hdr = (const rvcn_dec_message_header_t *)g.last_dec_msg;
        const rvcn_dec_message_index_t *idx = (const rvcn_dec_message_index_t *)(g.last_dec_msg + 24u);
        const rvcn_dec_message_decode_t *dec = (const rvcn_dec_message_decode_t *)(g.last_dec_msg + 72u);
        const rvcn_dec_message_avc_t *avc = (const rvcn_dec_message_avc_t *)(g.last_dec_msg + 428u);
        assert(hdr->header_size == 40u && hdr->num_buffers == 3u);
        assert(idx[1].message_id == RDECODE_MESSAGE_AVC);
        assert(idx[2].message_id == RDECODE_MESSAGE_DYNAMIC_DPB);
        assert(dec->stream_type == GARNET_VCN5_DEC_STREAM_AVC);
        assert(dec->width_in_samples == 320u && dec->height_in_samples == 192u);
        assert(dec->dpb_size == 0u && dec->decode_flags == 1u);
        assert(avc->profile == RDECODE_H264_PROFILE_HIGH); /* High profile from kH264Sps */
        assert(avc->chroma_format == 1u && avc->bit_depth_luma_minus8 == 0u);
        assert(avc->num_ref_frames > 0u);
        assert(g.last_dec_table_bytes >= sizeof(rvcn_dec_avc_its_t));
        const rvcn_dec_avc_its_t *its = (const rvcn_dec_avc_its_t *)g.last_dec_table;
        assert(its->scaling_list_4x4[0][0] == 16u && its->scaling_list_8x8[0][0] == 16u);

        /* 4-byte AVCC length-prefixed submit of the exact same IDR NALU */
        uint8_t avcc[sizeof(kH264IdrAnnexB)];
        const uint32_t nal_len = (uint32_t)(sizeof(kH264IdrAnnexB) - 4u);
        avcc[0] = (uint8_t)(nal_len >> 24); avcc[1] = (uint8_t)(nal_len >> 16);
        avcc[2] = (uint8_t)(nal_len >> 8);  avcc[3] = (uint8_t)nal_len;
        memcpy(avcc + 4, kH264IdrAnnexB + 4, nal_len);
        job.bitstream = avcc;
        job.bitstream_bytes = sizeof(avcc);
        job.nal_length_size = 4u;
        uint64_t f2 = 0ull;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f2) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f2, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);

        /* Missing h264_params must fail closed (NEVER emit zeroed stub DEC_MSG!) */
        job.h264_params = NULL;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f2) == GARNET_VCN5_ERR_UNSUPPORTED_PROFILE);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
    }

    /* 2b. Real HEVC 10-bit Main10 decode (serialized VPS/SPS/PPS -> parsed -> DEC_MSG) */
    {
        uint8_t hevc_hdr[256];
        const size_t hdr_len = garnet_vcn5_serialize_hevc_vps_sps_pps(
            NULL, 320u, 180u, 10u, 120u, false, hevc_hdr, sizeof(hevc_hdr));
        assert(hdr_len > 30u);
        const uint8_t *nals[4];
        size_t sizes[4];
        assert(split_annexb_nals(hevc_hdr, hdr_len, nals, sizes) == 3u);
        struct garnet_vt_h265_parameters params;
        struct garnet_vt_h265_dpb dpb;
        memset(&dpb, 0, sizeof(dpb));
        assert(garnet_vt_h265_parameters_init(&params, nals, sizes) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_HEVC, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 10u,
        };
        struct garnet_vcn5_session *sess = NULL;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        /* Valid HEVC IDR_W_RADL (type=19, first=1, no_output=0, pps=0, slice_type=I(2)) */
        static const uint8_t kHevcIdr[] = { 0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAE, 0x80 };
        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.bitstream = kHevcIdr;
        job.bitstream_bytes = sizeof(kHevcIdr);
        job.width = 320u; job.height = 180u;
        job.h265_params = &params;
        job.h265_dpb = &dpb;
        uint64_t f1 = 0ull;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f1) == GARNET_VCN5_OK);
        bool done = false;
        assert(garnet_vcn5_session_query_fence(sess, f1, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);

        assert(g.last_dec_msg_bytes == GARNET_VCN5_DEC_MSG_HEVC_BYTES);
        const rvcn_dec_message_hevc_t *hevc = (const rvcn_dec_message_hevc_t *)(g.last_dec_msg + 428u);
        assert(hevc->bit_depth_luma_minus8 == 2u && hevc->bit_depth_chroma_minus8 == 2u);
        assert(hevc->p010_mode == 1u && hevc->msb_mode == 1u);
        assert(hevc->sps_info_flags != 0u);
        assert(dpb.initialized && dpb.active != 0u);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);

        /* 10-bit HEVC stream on an 8-bit session MUST fail closed (never set luma_10to8 != 0)! */
        const struct garnet_vcn5_profile_desc prof8 = {
            .codec = GARNET_VCN5_CODEC_HEVC, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 8u,
        };
        sess = NULL;
        assert(garnet_vcn5_session_open(&prof8, &xport, &sess, &reason) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f1) == GARNET_VCN5_ERR_UNSUPPORTED_PROFILE);
        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
    }

    /* 2c. Real AV1 KEY + INTER decode -> verify rvcn_dec_message_av1_t + hw_ctx VCN5 CDFs! */
    {
        uint8_t seq_obu[64], seq_payload[64], key_obu[96], inter_obu[96];
        size_t seq_payload_len = 0u;
        assert(test_build_av1_seq_obu(seq_obu, sizeof(seq_obu), 320u, 180u, false,
                                      seq_payload, &seq_payload_len) > 0u);
        const size_t key_len = test_build_av1_frame_obu(key_obu, sizeof(key_obu), true, 0u, 320u, 180u);
        const size_t inter_len = test_build_av1_frame_obu(inter_obu, sizeof(inter_obu), false, 1u, 320u, 180u);

        struct garnet_vt_av1_parameters av1_params;
        struct garnet_vt_av1_dpb av1_dpb;
        memset(&av1_dpb, 0, sizeof(av1_dpb));
        assert(garnet_vt_av1_parse_sequence(&av1_params, seq_payload, seq_payload_len) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_AV1, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.bitstream = key_obu; job.bitstream_bytes = key_len;
        job.width = 320u; job.height = 180u;
        job.av1_params = &av1_params; job.av1_dpb = &av1_dpb;
        uint64_t f1 = 0ull, f2 = 0ull;
        bool done = false;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f1) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f1, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);

        assert(g.last_ib_words[6] == GARNET_VCN5_DEC_FLAG_PROBABILITY);
        assert(g.last_dec_msg_bytes == GARNET_VCN5_DEC_MSG_AV1_BYTES);
        const rvcn_dec_message_av1_t *av1 = (const rvcn_dec_message_av1_t *)(g.last_dec_msg + 428u);
        assert(av1->width == 320u && av1->height == 180u);
        assert(av1->tile_cols == 1u && av1->tile_rows == 1u);
        assert(av1->tile_info[0].size == 4u && av1->tile_size_bytes == 0xffu);
        assert(av1->base_qindex == 100u && av1->qm_y == (int8_t)-1);
        assert(av1->profile == 0u &&
               (av1->frame_header_flags & (1u << RDECODE_FRAME_HDR_INFO_AV1_SHOW_FRAME_SHIFT)) != 0u);
        /* Verify hw_ctx was initialized with real Mesa VCN5 AV1 default CDFs (non-zero!) */
        uint32_t nonzero = 0u;
        for (size_t i = 0u; i < sizeof(g.last_av1_hw_ctx_sample); ++i) {
            if (g.last_av1_hw_ctx_sample[i] != 0u) nonzero++;
        }
        assert(nonzero > 16u);

        /* Submit INTER frame referencing KEY frame */
        job.bitstream = inter_obu; job.bitstream_bytes = inter_len;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f2) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f2, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(av1->frame_type == 1u);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
    }

    /* 2d. Real H.264 & HEVC encode -> inspect SLICE_HEADER (0x0b), CTX (0x11 ctxVa==0), & SPS/PPS round-trip! */
    {
        struct garnet_vcn5_profile_desc eprof;
        memset(&eprof, 0, sizeof(eprof));
        eprof.codec = GARNET_VCN5_CODEC_H264;
        eprof.direction = GARNET_VCN5_DIR_ENCODE;
        eprof.width = 320u; eprof.height = 180u; eprof.bit_depth = 8u;
        eprof.profile_idc = 100u; eprof.level_idc = 41u; eprof.cabac = true;
        eprof.rc.mode = GARNET_VCN5_RC_CBR;
        eprof.rc.target_bitrate = 2000000u;
        eprof.rc.peak_bitrate = 2000000u;
        eprof.rc.fps_num = 30u; eprof.rc.fps_den = 1u;

        struct garnet_vcn5_session *sess = NULL;
        assert(garnet_vcn5_session_open(&eprof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        /* Verify init IB emitted 0x06 RC_SESSION, 0x07 RC_LAYER, 0x08 RC_PER_PIC, 0x01000004 INIT_RC */
        bool saw_rc_sess = false, saw_rc_layer = false, saw_rc_pic = false, saw_init_rc = false;
        for (uint32_t off = 15u; off + 2u <= g.last_ib_dwords; ) {
            const uint32_t bytes = g.last_ib_words[off];
            const uint32_t op = g.last_ib_words[off + 1u];
            if (op == GARNET_VCN5_ENC_OP_RC_SESSION) saw_rc_sess = true;
            if (op == GARNET_VCN5_ENC_OP_RC_LAYER) saw_rc_layer = true;
            if (op == GARNET_VCN5_ENC_OP_RC_PER_PIC) saw_rc_pic = true;
            if (op == GARNET_VCN5_ENC_OP_INIT_RC) saw_init_rc = true;
            off += bytes / 4u;
        }
        assert(saw_rc_sess && saw_rc_layer && saw_rc_pic && saw_init_rc);

        uint8_t in_y[512u * 180u];
        uint8_t in_uv[512u * 90u];
        memset(in_y, 0x80, sizeof(in_y));
        memset(in_uv, 0x80, sizeof(in_uv));
        uint8_t out_bs[256];
        memset(out_bs, 0, sizeof(out_bs));
        struct garnet_vcn5_encode_job ej;
        memset(&ej, 0, sizeof(ej));
        ej.input_luma = in_y; ej.input_luma_bytes = sizeof(in_y);
        ej.input_chroma = in_uv; ej.input_chroma_bytes = sizeof(in_uv);
        ej.luma_pitch = 512u; ej.chroma_pitch = 256u;
        ej.force_keyframe = true; ej.qp = 26;
        ej.prepend_param_sets = true;
        ej.out_bitstream = out_bs;
        ej.out_bitstream_capacity = sizeof(out_bs);
        uint64_t f1 = 0ull;
        assert(garnet_vcn5_session_submit_encode(sess, &ej, &f1) == GARNET_VCN5_OK);

        /* Inspect encode frame IB: 0x0b SLICE_HEADER non-zero instructions & 0x11 ctxVa == 0! */
        bool saw_slice_hdr = false, saw_ctx = false;
        for (uint32_t off = 15u; off + 2u <= g.last_ib_dwords; ) {
            const uint32_t bytes = g.last_ib_words[off];
            const uint32_t op = g.last_ib_words[off + 1u];
            if (op == GARNET_VCN5_ENC_OP_SLICE_HEADER) {
                saw_slice_hdr = true;
                assert(bytes == 200u);
                assert(g.last_ib_words[off + 2u] != 0u); /* non-zero bitstream_template_0 */
                assert(g.last_ib_words[off + 18u] != 0u); /* first instruction present */
            } else if (op == GARNET_VCN5_ENC_OP_CTX_BUFFER) {
                saw_ctx = true;
                assert(g.last_ib_words[off + 2u] == 0u && g.last_ib_words[off + 3u] == 0u); /* ctxVa == 0 */
                assert(g.last_ib_words[off + 4u] == 2u); /* 2 recon slots */
            }
            off += bytes / 4u;
        }
        assert(saw_slice_hdr && saw_ctx);

        bool done = false;
        size_t enc_bytes = 0u;
        assert(garnet_vcn5_session_query_fence(sess, f1, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, &enc_bytes) == GARNET_VCN5_OK);
        assert(done && enc_bytes > g.mock_encoded_bytes);
        /* Verify prepended Annex-B SPS + PPS round-trip parse cleanly via garnet_vt_h264_parameters_init! */
        const uint8_t *nals[4];
        size_t sizes[4];
        assert(split_annexb_nals(out_bs, enc_bytes, nals, sizes) == 3u);
        assert((nals[0][0] & 0x1Fu) == 7u && (nals[1][0] & 0x1Fu) == 8u && (nals[2][0] & 0x1Fu) == 5u);
        struct garnet_vt_h264_parameters parsed_h264;
        assert(garnet_vt_h264_parameters_init(&parsed_h264, nals[0], sizes[0], nals[1], sizes[1]) == VK_SUCCESS);
        assert(parsed_h264.sps.profile_idc == 100u && parsed_h264.pps.flags.entropy_coding_mode_flag == 1u);

        /* Verify RC ABI values (VBR=2, CBR=3) and mid-stream RC override emits RC re-init IB before frame IB. */
        assert(GARNET_VCN5_RC_VBR == 2u && GARNET_VCN5_RC_CBR == 3u);
        const uint32_t submits_before_rc = g.total_submits;
        ej.force_keyframe = false;
        ej.prepend_param_sets = false;
        ej.has_rc_override = true;
        ej.rc_override = (struct garnet_vcn5_encode_rc_params){
            .mode = GARNET_VCN5_RC_VBR,
            .target_bitrate = 4000000u,
            .peak_bitrate = 6000000u,
            .fps_num = 60u,
            .fps_den = 1u,
            .qp_i = 24,
            .qp_p = 24,
            .min_qp = 1,
            .max_qp = 51,
        };
        uint64_t f2 = 0ull;
        assert(garnet_vcn5_session_submit_encode(sess, &ej, &f2) == GARNET_VCN5_OK);
        /* 2 submits: 1 RC re-init control IB + 1 frame encode IB. */
        assert(g.total_submits == submits_before_rc + 2u);
        assert(garnet_vcn5_session_query_fence(sess, f2, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, &enc_bytes) == GARNET_VCN5_OK);
        assert(done);

        /* Verify HEVC PPS + deblock + slice header respect cu_qp_delta_enabled_flag=0 and lf_across=0. */
        struct garnet_vt_h265_encoder hevc_enc;
        assert(garnet_vt_h265_encode_parameters(&hevc_enc, (VkExtent2D){320u, 192u}, 8u,
                                                STD_VIDEO_H265_LEVEL_IDC_4_0) == VK_SUCCESS);
        hevc_enc.pps.flags.cu_qp_delta_enabled_flag = 0u;
        hevc_enc.pps.flags.pps_loop_filter_across_slices_enabled_flag = 0u;
        uint8_t hevc_hdr[512];
        const size_t hevc_hdr_n = garnet_vcn5_serialize_hevc_vps_sps_pps(
            &hevc_enc, 320u, 180u, 8u, 120u, false, hevc_hdr, sizeof(hevc_hdr));
        assert(hevc_hdr_n > 0u);
        const uint8_t *hnals[4];
        size_t hsizes[4];
        assert(split_annexb_nals(hevc_hdr, hevc_hdr_n, hnals, hsizes) == 3u);
        struct garnet_vt_h265_parameters parsed_hevc;
        assert(garnet_vt_h265_parameters_init(&parsed_hevc, hnals, hsizes) == VK_SUCCESS);
        assert(parsed_hevc.pps.flags.cu_qp_delta_enabled_flag == 0u);
        assert(parsed_hevc.pps.flags.pps_loop_filter_across_slices_enabled_flag == 0u);
        uint32_t hevc_ib[1600];
        struct garnet_vcn5_encode_frame_desc hdesc;
        memset(&hdesc, 0, sizeof(hdesc));
        hdesc.codec = GARNET_VCN5_CODEC_HEVC;
        hdesc.coded_width = 320u; hdesc.coded_height = 192u;
        hdesc.pad_width = 0u; hdesc.pad_height = 12u;
        hdesc.bit_depth = 8u;
        hdesc.pic_type = GARNET_VCN5_ENC_PIC_IDR;
        hdesc.task_id = 1u;
        hdesc.allowed_max_bs = 65536u; hdesc.bs_size = 65536u;
        hdesc.in_luma_pitch = 320u; hdesc.in_chroma_pitch = 160u;
        hdesc.recon_idx = 0u; hdesc.num_recon_slots = 2u;
        hdesc.session_ctx_va = 0x100000ull;
        hdesc.in_luma_va = 0x200000ull; hdesc.in_chroma_va = 0x220000ull;
        hdesc.bs_va = 0x300000ull; hdesc.fb_va = 0x400000ull;
        hdesc.dpb_luma_pitch = 512u;
        hdesc.dpb_luma_va[0] = 0x500000ull; hdesc.dpb_chroma_va[0] = 0x520000ull; hdesc.dpb_meta_va[0] = 0x530000ull;
        hdesc.dpb_luma_va[1] = 0x600000ull; hdesc.dpb_chroma_va[1] = 0x620000ull; hdesc.dpb_meta_va[1] = 0x630000ull;
        hdesc.qp = 24;
        hdesc.h265_enc = &hevc_enc;
        const uint32_t hevc_ib_dw = garnet_vcn5_build_encode_frame_ib(hevc_ib, 1600u, &hdesc);
        assert(hevc_ib_dw > 0u);
        bool saw_hevc_deblock = false;
        for (uint32_t off = 15u; off + 3u <= hevc_ib_dw; ) {
            const uint32_t b = hevc_ib[off];
            const uint32_t op = hevc_ib[off + 1u];
            if (op == GARNET_VCN5_ENC_OP_HEVC_DEBLOCK) {
                saw_hevc_deblock = true;
                assert(hevc_ib[off + 2u] == 0u);
            }
            off += b / 4u;
        }
        assert(saw_hevc_deblock);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
    }

    mock_grnt_destroy(&g);
    puts("PASS 2/10 Real MIT Mesa H.264/HEVC-10b/AV1 DEC_MSG, AV1 CDFs, ENC RC/SLICE_HEADER & SPS/PPS");
}

/* ---------- Suite 3: Multi-Concurrent 16-Slot Per-Owner Cap, kIOReturnBusy & Slot-Sweep ---------- */

static void test_suite3_multi_concurrent_16_ooo_and_busy(void) {
    unsetenv("GARNET_VCN_NATIVE");
    struct mock_grnt g;
    mock_grnt_init(&g);
    g.manual_retire = true;
    const struct garnet_vcn5_transport xport = make_mock_transport(&g);

    struct garnet_vcn5_client *client = NULL;
    enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
    assert(garnet_vcn5_client_open(&xport, &client, &reason) == GARNET_VCN5_OK);
    assert(client != NULL && reason == GARNET_VCN5_FALLBACK_NONE);

    struct garnet_vcn5_bo ib_bo;
    assert(garnet_vcn5_bo_alloc(client, 4096u, 4096u, RDNA4N_GEM_DOMAIN_GTT,
                                RDNA4N_GEM_CPU_ACCESS_REQUIRED,
                                RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE | RDNA4N_VM_PAGE_EXECUTABLE,
                                &ib_bo) == GARNET_VCN5_OK);
    const uint32_t dw = garnet_vcn5_build_common_fence_ib((uint32_t *)ib_bo.cpu_ptr, 1024u,
                                                          ib_bo.gpu_va + 2048u, 0x12345678u);
    assert(dw == 9u);

    /* Inject kIOReturnBusy on submit #3 -> client retries transparently without poisoning! */
    g.busy_submit_once = 3;

    /* Fill all 16 per-owner concurrent in-flight slots (GARNET_VCN5_MAX_OWNER_INFLIGHT = 16). */
    uint64_t jobs[GARNET_VCN5_MAX_OWNER_INFLIGHT];
    for (uint32_t i = 0u; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; ++i) {
        assert(garnet_vcn5_client_submit_ib(client, &ib_bo, dw, &jobs[i]) == GARNET_VCN5_OK);
        assert(jobs[i] == i + 1u);
    }
    struct garnet_vcn5_stats st;
    garnet_vcn5_client_get_stats(client, &st);
    assert(st.active_jobs == GARNET_VCN5_MAX_OWNER_INFLIGHT);
    assert(st.total_submits == GARNET_VCN5_MAX_OWNER_INFLIGHT);
    assert(st.total_busy_retries >= 1u);

    /* 17th concurrent job backpressures cleanly with GARNET_VCN5_ERR_BUSY (NO poisoning!). */
    uint64_t extra = 0ull;
    assert(garnet_vcn5_client_submit_ib(client, &ib_bo, dw, &extra) == GARNET_VCN5_ERR_BUSY);

    /* Retire odd jobs out-of-order (simulate VCN1 finishing faster than VCN0). */
    for (uint32_t i = 1u; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; i += 2u) {
        g.seq_done[i + 1u] = true;
    }
    for (uint32_t i = 1u; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; i += 2u) {
        bool done = false;
        assert(garnet_vcn5_client_wait_job(client, jobs[i], 0ull, &done) == GARNET_VCN5_OK);
        assert(done == true);
    }
    /* Even jobs must still report pending (not falsely retired!). */
    for (uint32_t i = 0u; i < GARNET_VCN5_MAX_OWNER_INFLIGHT; i += 2u) {
        bool done = true;
        assert(garnet_vcn5_client_wait_job(client, jobs[i], 0ull, &done) == GARNET_VCN5_OK);
        assert(done == false);
    }
    garnet_vcn5_client_get_stats(client, &st);
    assert(st.active_jobs == 8u && st.total_retires == 8u);

    /* Submit 8 new jobs into freed slots while 8 older even jobs are still in flight. */
    uint64_t batch2[8];
    for (uint32_t i = 0u; i < 8u; ++i) {
        assert(garnet_vcn5_client_submit_ib(client, &ib_bo, dw, &batch2[i]) == GARNET_VCN5_OK);
    }
    garnet_vcn5_client_get_stats(client, &st);
    assert(st.active_jobs == 16u);

    /* Mark all remaining sequences done and flush cleanly. */
    for (uint32_t s = 0u; s < MOCK_MAX_SEQS; ++s) g.seq_done[s] = true;
    assert(garnet_vcn5_client_flush(client, GARNET_VCN5_DEFAULT_TIMEOUT_NS) == GARNET_VCN5_OK);
    garnet_vcn5_client_get_stats(client, &st);
    assert(st.active_jobs == 0u && st.total_retires == 24u);

    garnet_vcn5_bo_free(client, &ib_bo);
    garnet_vcn5_client_close(client);
    mock_grnt_assert_no_leaks(&g);
    mock_grnt_destroy(&g);

    /* Test 16 concurrent real AV1 decode frames with OOO reverse retirement + zero leaks */
    mock_grnt_init(&g);
    const struct garnet_vcn5_transport xport2 = make_mock_transport(&g);
    uint8_t seq_obu[64], seq_payload[64], key_obu[96];
    size_t seq_payload_len = 0u;
    assert(test_build_av1_seq_obu(seq_obu, sizeof(seq_obu), 320u, 180u, true,
                                  seq_payload, &seq_payload_len) > 0u);
    const size_t key_len = test_build_av1_frame_obu(key_obu, sizeof(key_obu), true, 0u, 320u, 180u);
    struct garnet_vt_av1_parameters av1_params;
    struct garnet_vt_av1_dpb av1_dpb;
    memset(&av1_dpb, 0, sizeof(av1_dpb));
    assert(garnet_vt_av1_parse_sequence(&av1_params, seq_payload, seq_payload_len) == VK_SUCCESS);

    const struct garnet_vcn5_profile_desc av1_prof = {
        .codec = GARNET_VCN5_CODEC_AV1, .direction = GARNET_VCN5_DIR_DECODE,
        .width = 320u, .height = 180u, .bit_depth = 10u,
    };
    struct garnet_vcn5_session *sess = NULL;
    /* External VMID/queue contention: session open + decode submit with 0 own in-flight
     * jobs must survive multi-attempt kIOReturnBusy backoff without poisoning, and bounded
     * persistent busy must return GARNET_VCN5_ERR_BUSY while leaving session healthy. */
    g.busy_submit_burst = 4u;
    assert(garnet_vcn5_session_open(&av1_prof, &xport2, &sess, &reason) == GARNET_VCN5_OK);
    assert(g.busy_submit_burst == 0u);
    /* AV1 decode's 9 GPU-only DPB slots must land in VRAM (no CPU maps) so concurrent
     * 4K10 sessions do not exhaust the global 4 GiB GTT/sysmem cap. */
    assert(g.vram_bo_allocs == 9u);
    assert(g.live_cpu_maps == 3u); /* session_ctx + session_ib + session_msg only */
    {
        struct garnet_vcn5_decode_job bj;
        memset(&bj, 0, sizeof(bj));
        bj.bitstream = key_obu; bj.bitstream_bytes = key_len;
        bj.width = 320u; bj.height = 180u;
        bj.av1_params = &av1_params; bj.av1_dpb = &av1_dpb;
        uint64_t bf = 0ull;
        g.busy_submit_burst = 5u;
        assert(garnet_vcn5_session_submit_decode(sess, &bj, &bf) == GARNET_VCN5_OK && bf != 0ull);
        assert(g.busy_submit_burst == 0u);
        bool bdone = false;
        assert(garnet_vcn5_session_query_fence(sess, bf, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &bdone, NULL) == GARNET_VCN5_OK);
        assert(bdone == true);

        /* Persistent busy past short timeout returns BUSY without poisoning session. */
        bj.timeout_ns = 3000000ull; /* 3 ms */
        g.busy_submit_burst = 1000u;
        assert(garnet_vcn5_session_submit_decode(sess, &bj, &bf) == GARNET_VCN5_ERR_BUSY);
        g.busy_submit_burst = 0u;
        bj.timeout_ns = GARNET_VCN5_DEFAULT_TIMEOUT_NS;
        assert(garnet_vcn5_session_submit_decode(sess, &bj, &bf) == GARNET_VCN5_OK && bf != 0ull);
        assert(garnet_vcn5_session_query_fence(sess, bf, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &bdone, NULL) == GARNET_VCN5_OK);
        assert(bdone == true);
    }
    g.manual_retire = true;
    uint64_t f[16];
    for (uint32_t i = 0u; i < 16u; ++i) {
        struct garnet_vcn5_decode_job j;
        memset(&j, 0, sizeof(j));
        j.bitstream = key_obu; j.bitstream_bytes = key_len;
        j.width = 320u; j.height = 180u;
        j.av1_params = &av1_params; j.av1_dpb = &av1_dpb;
        assert(garnet_vcn5_session_submit_decode(sess, &j, &f[i]) == GARNET_VCN5_OK);
    }
    for (int i = 15; i >= 0; --i) {
        g.seq_done[4u + (uint32_t)i] = true; /* seq 1=create, 2..3=busy backoff frames */
        bool done = false;
        assert(garnet_vcn5_session_query_fence(sess, f[i], true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK);
        assert(done == true);
    }
    g.manual_retire = false;
    garnet_vcn5_session_close(sess);
    mock_grnt_assert_no_leaks(&g);
    mock_grnt_destroy(&g);

    /* Test encode slot-sweep preservation: 16 encode frames done, #17 sweeps a slot,
     * querying ALL 16 older fences MUST still return exact encoded_bytes via retired_ring! */
    mock_grnt_init(&g);
    const struct garnet_vcn5_transport xport3 = make_mock_transport(&g);
    const struct garnet_vcn5_profile_desc enc_prof = {
        .codec = GARNET_VCN5_CODEC_H264, .direction = GARNET_VCN5_DIR_ENCODE,
        .width = 320u, .height = 180u, .bit_depth = 8u,
    };
    assert(garnet_vcn5_session_open(&enc_prof, &xport3, &sess, &reason) == GARNET_VCN5_OK);
    assert(g.vram_bo_allocs == 2u); /* 2 GPU-only encode recon BOs in VRAM */
    /* Also verify graceful GTT fallback when VRAM allocation is unavailable. */
    {
        struct mock_grnt gfb;
        mock_grnt_init(&gfb);
        gfb.fail_vram_alloc = true;
        const struct garnet_vcn5_transport xfb = make_mock_transport(&gfb);
        struct garnet_vcn5_session *sfb = NULL;
        assert(garnet_vcn5_session_open(&enc_prof, &xfb, &sfb, &reason) == GARNET_VCN5_OK);
        assert(gfb.vram_bo_allocs == 0u && gfb.gtt_bo_allocs >= 4u);
        garnet_vcn5_session_close(sfb);
        mock_grnt_assert_no_leaks(&gfb);
        mock_grnt_destroy(&gfb);
    }
    uint8_t enc_y[512u * 180u];
    uint8_t enc_uv[512u * 90u];
    memset(enc_y, 0x40, sizeof(enc_y));
    memset(enc_uv, 0x80, sizeof(enc_uv));
    uint8_t bs_bufs[17][64];
    uint64_t ef[17];
    for (uint32_t i = 0u; i < 17u; ++i) {
        g.mock_encoded_bytes = 20u + i;
        struct garnet_vcn5_encode_job ej;
        memset(&ej, 0, sizeof(ej));
        ej.input_luma = enc_y; ej.input_luma_bytes = sizeof(enc_y);
        ej.input_chroma = enc_uv; ej.input_chroma_bytes = sizeof(enc_uv);
        ej.luma_pitch = 512u; ej.chroma_pitch = 256u;
        ej.force_keyframe = (i == 0u); ej.qp = 26;
        ej.prepend_param_sets = false;
        ej.out_bitstream = bs_bufs[i];
        ej.out_bitstream_capacity = sizeof(bs_bufs[i]);
        assert(garnet_vcn5_session_submit_encode(sess, &ej, &ef[i]) == GARNET_VCN5_OK);
    }
    for (uint32_t i = 0u; i < 17u; ++i) {
        bool done = false;
        size_t enc_bytes = 0u;
        assert(garnet_vcn5_session_query_fence(sess, ef[i], true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, &enc_bytes) == GARNET_VCN5_OK);
        assert(done && enc_bytes == 20u + i);
        assert(bs_bufs[i][4] == 0x65u);
    }
    garnet_vcn5_session_close(sess);
    mock_grnt_assert_no_leaks(&g);
    mock_grnt_destroy(&g);

    puts("PASS 3/10 Multi-concurrent 16-slot OOO retire, kIOReturnBusy retry & slot-sweep bytes");
}

/* ---------- Suite 4: VA-Allocator Reuse (500 Cycles) & Concurrent Wait+Submit Lock Release ---------- */

struct concurrent_wait_arg {
    struct garnet_vcn5_session *sess;
    uint64_t fence;
    enum garnet_vcn5_status st;
    bool done;
};

static void *concurrent_wait_thread(void *p) {
    struct concurrent_wait_arg *a = (struct concurrent_wait_arg *)p;
    a->st = garnet_vcn5_session_query_fence(a->sess, a->fence, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &a->done, NULL);
    return NULL;
}

struct concurrent_submit_arg {
    struct garnet_vcn5_session *sess;
    const struct garnet_vt_h264_parameters *params;
    uint32_t count;
    _Atomic uint32_t ok_count;
};

static void *concurrent_submit_thread(void *p) {
    struct concurrent_submit_arg *a = (struct concurrent_submit_arg *)p;
    struct garnet_vt_h264_dpb local_dpb;
    memset(&local_dpb, 0, sizeof(local_dpb));
    for (uint32_t i = 0u; i < a->count; ++i) {
        struct garnet_vcn5_decode_job j;
        memset(&j, 0, sizeof(j));
        j.bitstream = kH264IdrAnnexB;
        j.bitstream_bytes = sizeof(kH264IdrAnnexB);
        j.width = 320u; j.height = 180u;
        j.h264_params = a->params;
        j.h264_dpb = &local_dpb;
        uint64_t f = 0ull;
        if (garnet_vcn5_session_submit_decode(a->sess, &j, &f) == GARNET_VCN5_OK && f != 0ull) {
            bool done = false;
            if (garnet_vcn5_session_query_fence(a->sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done) {
                atomic_fetch_add(&a->ok_count, 1u);
            }
        }
    }
    return NULL;
}

static void test_suite4_va_reuse_and_concurrent_wait(void) {
    unsetenv("GARNET_VCN_NATIVE");

    /* 4a. 500 BO alloc/free cycles of 1 MiB each inside a 64 MiB VA window -> proves VA coalescing reuse! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.va_end_override = 0x100000000ull + (64ull << 20); /* only 64 MiB VA space! */
        const struct garnet_vcn5_transport xport = make_mock_transport(&g);

        struct garnet_vcn5_client *client = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_client_open(&xport, &client, &reason) == GARNET_VCN5_OK);

        for (uint32_t i = 0u; i < 500u; ++i) {
            struct garnet_vcn5_bo bo;
            assert(garnet_vcn5_bo_alloc(client, 1ull << 20, 4096u, RDNA4N_GEM_DOMAIN_GTT,
                                        RDNA4N_GEM_CPU_ACCESS_REQUIRED,
                                        RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE,
                                        &bo) == GARNET_VCN5_OK);
            assert(bo.gpu_va >= 0x100000000ull && bo.gpu_va + bo.size <= g.va_end_override);
            assert(bo.size == (1ull << 20) && bo.domain == RDNA4N_GEM_DOMAIN_GTT &&
                   bo.placement == (RDNA4N_PLACED_CPU_MAPPABLE | RDNA4N_PLACED_ZEROED));
            garnet_vcn5_bo_free(client, &bo);
        }
        garnet_vcn5_client_close(client);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    /* 4b. Blocking wait releases client->lock & session->lock so another thread can submit concurrently! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        const struct garnet_vcn5_transport xport = make_mock_transport(&g);

        struct garnet_vt_h264_parameters params;
        struct garnet_vt_h264_dpb dpb;
        memset(&dpb, 0, sizeof(dpb));
        const uint8_t *spsL[1] = { kH264Sps }; const size_t spsS[1] = { sizeof(kH264Sps) };
        const uint8_t *ppsL[1] = { kH264Pps }; const size_t ppsS[1] = { sizeof(kH264Pps) };
        assert(garnet_vt_h264_parameters_init_many(&params, spsL, spsS, 1u, ppsL, ppsS, 1u) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_H264, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.bitstream = kH264IdrAnnexB; job.bitstream_bytes = sizeof(kH264IdrAnnexB);
        job.width = 320u; job.height = 180u;
        job.h264_params = &params; job.h264_dpb = &dpb;

        g.manual_retire = true;
        uint64_t f1 = 0ull, f2 = 0ull;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f1) == GARNET_VCN5_OK);

        g.block_wait_until_flag = true;
        atomic_store(&g.wait_entered, false);
        atomic_store(&g.wait_release, false);

        struct concurrent_wait_arg warg = { .sess = sess, .fence = f1, .st = GARNET_VCN5_ERR_WAIT, .done = false };
        pthread_t th;
        assert(pthread_create(&th, NULL, concurrent_wait_thread, &warg) == 0);
        while (!atomic_load(&g.wait_entered)) {
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }

        /* While Thread A is blocked in wait_seq, Thread B MUST submit f2 without deadlock! */
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f2) == GARNET_VCN5_OK);
        assert(f2 > f1);

        /* Mark both done and release Thread A */
        g.seq_done[2u] = true;
        g.seq_done[3u] = true;
        g.block_wait_until_flag = false;
        atomic_store(&g.wait_release, true);
        assert(pthread_join(th, NULL) == 0);
        assert(warg.st == GARNET_VCN5_OK && warg.done);

        bool done2 = false;
        assert(garnet_vcn5_session_query_fence(sess, f2, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done2, NULL) == GARNET_VCN5_OK && done2);
        g.manual_retire = false;
        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    /* 4c. 4-thread concurrent submit_decode stress test -> proves zero slot-claim TOCTOU race! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        const struct garnet_vcn5_transport xport = make_mock_transport(&g);

        struct garnet_vt_h264_parameters params;
        const uint8_t *spsL[1] = { kH264Sps }; const size_t spsS[1] = { sizeof(kH264Sps) };
        const uint8_t *ppsL[1] = { kH264Pps }; const size_t ppsS[1] = { sizeof(kH264Pps) };
        assert(garnet_vt_h264_parameters_init_many(&params, spsL, spsS, 1u, ppsL, ppsS, 1u) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_H264, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        pthread_t threads[4];
        struct concurrent_submit_arg args[4];
        for (uint32_t t = 0u; t < 4u; ++t) {
            args[t] = (struct concurrent_submit_arg){ .sess = sess, .params = &params, .count = 8u, .ok_count = 0u };
            assert(pthread_create(&threads[t], NULL, concurrent_submit_thread, &args[t]) == 0);
        }
        uint32_t total_ok = 0u;
        for (uint32_t t = 0u; t < 4u; ++t) {
            assert(pthread_join(threads[t], NULL) == 0);
            total_ok += atomic_load(&args[t].ok_count);
        }
        assert(total_ok == 32u);
        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    puts("PASS 4/10 VA free-list reuse (500 cycles/64MiB), BO out4 mapping & concurrent submit/wait");
}

/* ---------- Suite 5: AppleGVA lockSurface Pixel Writeback, Close-Drain & Timeout BO Quarantine ---------- */

struct tracked_surf_owner {
    uint8_t *buf;
    _Atomic uint32_t retains;
    _Atomic uint32_t releases;
    _Atomic uint32_t locks;
    _Atomic uint32_t unlocks;
};

static void tracked_surf_retain(const void *owner) {
    struct tracked_surf_owner *o = (struct tracked_surf_owner *)(uintptr_t)owner;
    atomic_fetch_add(&o->retains, 1u);
}
static void tracked_surf_release(const void *owner) {
    struct tracked_surf_owner *o = (struct tracked_surf_owner *)(uintptr_t)owner;
    atomic_fetch_add(&o->releases, 1u);
}
static void *tracked_surf_lock(const void *owner, bool ro) {
    (void)ro;
    struct tracked_surf_owner *o = (struct tracked_surf_owner *)(uintptr_t)owner;
    atomic_fetch_add(&o->locks, 1u);
    return o->buf;
}
static void tracked_surf_unlock(const void *owner, bool ro) {
    (void)ro;
    struct tracked_surf_owner *o = (struct tracked_surf_owner *)(uintptr_t)owner;
    atomic_fetch_add(&o->unlocks, 1u);
}

static void test_suite5_writeback_drain_and_quarantine(void) {
    unsetenv("GARNET_VCN_NATIVE");

    /* 5a. AppleGVA lockSurface != NULL pixel writeback (surf.base == 0!) */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.write_mock_decode_pixels = true;
        g.mock_luma_byte = 0xABu;
        g.mock_chroma_byte = 0xCDu;
        const struct garnet_vcn5_transport xport = make_mock_transport(&g);
        garnet_vcn5_set_transport(&xport);
        mock_vk_reset();
        struct garnet_vt_device vkDev = make_mock_vk_device();

        void *surfBufVoid = NULL;
        assert(posix_memalign(&surfBufVoid, 4096u, 512u * 300u) == 0 && surfBufVoid != NULL);
        uint8_t *surfBuf = (uint8_t *)surfBufVoid;
        memset(surfBuf, 0x11, 512u * 300u);

        struct tracked_surf_owner owner = { .buf = surfBuf };
        struct garnet_vt_surface surf;
        memset(&surf, 0, sizeof(surf));
        surf.layout.width = 320u; surf.layout.height = 180u;
        surf.layout.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        surf.layout.pitch[0] = 512u; surf.layout.pitch[1] = 512u;
        surf.layout.offset[0] = 0u; surf.layout.offset[1] = 512u * 180u;
        surf.layout.bytes = 512u * 180u + 512u * 90u;
        surf.base = 0u; /* AppleGVA pattern: base==0, must go through lockSurface! */
        surf.owner = &owner;
        surf.id = 88u;

        const uint8_t *spsL[1] = { kH264Sps }; const size_t spsS[1] = { sizeof(kH264Sps) };
        const uint8_t *ppsL[1] = { kH264Pps }; const size_t ppsS[1] = { sizeof(kH264Pps) };
        struct garnet_vt_decode_config dcfg;
        memset(&dcfg, 0, sizeof(dcfg));
        dcfg.fourcc = 'avc1'; dcfg.width = 320u; dcfg.height = 180u; dcfg.bitDepth = 8u;
        dcfg.spsNals = spsL; dcfg.spsSizes = spsS; dcfg.spsCount = 1u;
        dcfg.ppsNals = ppsL; dcfg.ppsSizes = ppsS; dcfg.ppsCount = 1u;
        dcfg.surfaceOps = (struct garnet_vt_surface_ops){
            .retain = tracked_surf_retain,
            .release = tracked_surf_release,
            .lockSurface = tracked_surf_lock,
            .unlockSurface = tracked_surf_unlock,
        };

        struct garnet_vt_decode_engine *eng = NULL;
        assert(garnet_vt_decode_engine_create(&vkDev, &dcfg, &eng) == VK_SUCCESS);
        assert(garnet_vt_decode_engine_is_native(eng));

        struct garnet_vt_decode_submit req = {
            .bitstream = kH264IdrAnnexB, .bitstreamBytes = sizeof(kH264IdrAnnexB),
            .outputSurface = &surf,
        };
        uint64_t f1 = 0ull;
        assert(garnet_vt_decode_engine_submit(eng, &req, &f1) == VK_SUCCESS);
        enum garnet_vt_fence_status fst = GARNET_VT_FENCE_ERROR;
        assert(garnet_vt_decode_engine_query_fence(eng, f1, true, 0u, &fst) == VK_SUCCESS && fst == GARNET_VT_FENCE_COMPLETE);

        /* Verify real decoded Y (0xAB) & UV (0xCD) pixels landed in locked surface! */
        assert(surfBuf[0] == 0xABu && surfBuf[319] == 0xABu && surfBuf[512u * 179u + 319u] == 0xABu);
        assert(surfBuf[512u * 180u] == 0xCDu && surfBuf[512u * 180u + 319u] == 0xCDu);
        assert(atomic_load(&owner.locks) == 1u && atomic_load(&owner.unlocks) == 1u);
        assert(atomic_load(&owner.retains) == atomic_load(&owner.releases) && atomic_load(&owner.retains) >= 1u);

        owner.buf = NULL;
        uint64_t failedFence = 0ull;
        assert(garnet_vt_decode_engine_submit(eng, &req, &failedFence) == VK_SUCCESS);
        assert(garnet_vt_decode_engine_query_fence(eng, failedFence, true, 0u, &fst) != VK_SUCCESS);
        assert(fst == GARNET_VT_FENCE_ERROR);
        assert(atomic_load(&owner.locks) == 2u && atomic_load(&owner.unlocks) == 1u);
        assert(atomic_load(&owner.retains) == atomic_load(&owner.releases));

        garnet_vt_decode_engine_destroy(eng);
        garnet_vcn5_set_transport(NULL);
        free(surfBuf);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    /* 5b. Close-drain (4 pending jobs drained before BO free -> 0 leaks!) */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        const struct garnet_vcn5_transport xport = make_mock_transport(&g);

        struct garnet_vt_h264_parameters params;
        struct garnet_vt_h264_dpb dpb;
        memset(&dpb, 0, sizeof(dpb));
        const uint8_t *spsL[1] = { kH264Sps }; const size_t spsS[1] = { sizeof(kH264Sps) };
        const uint8_t *ppsL[1] = { kH264Pps }; const size_t ppsS[1] = { sizeof(kH264Pps) };
        assert(garnet_vt_h264_parameters_init_many(&params, spsL, spsS, 1u, ppsL, ppsS, 1u) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_H264, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.bitstream = kH264IdrAnnexB; job.bitstream_bytes = sizeof(kH264IdrAnnexB);
        job.width = 320u; job.height = 180u;
        job.h264_params = &params; job.h264_dpb = &dpb;

        for (uint32_t i = 0u; i < 4u; ++i) {
            uint64_t f = 0ull;
            assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        }
        /* Close WITHOUT explicitly querying fences -> must drain all 4 jobs then cleanly free all BOs! */
        const uint32_t waits_before = g.total_waits;
        garnet_vcn5_session_close(sess);
        assert(g.total_waits > waits_before);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    /* 5c. Timeout / wedged DMA BO quarantine: NEVER unmap or free in-flight BOs! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        const struct garnet_vcn5_transport xport = make_mock_transport(&g);

        struct garnet_vt_h264_parameters params;
        struct garnet_vt_h264_dpb dpb;
        memset(&dpb, 0, sizeof(dpb));
        const uint8_t *spsL[1] = { kH264Sps }; const size_t spsS[1] = { sizeof(kH264Sps) };
        const uint8_t *ppsL[1] = { kH264Pps }; const size_t ppsS[1] = { sizeof(kH264Pps) };
        assert(garnet_vt_h264_parameters_init_many(&params, spsL, spsS, 1u, ppsL, ppsS, 1u) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_H264, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.bitstream = kH264IdrAnnexB; job.bitstream_bytes = sizeof(kH264IdrAnnexB);
        job.width = 320u; job.height = 180u;
        job.h264_params = &params; job.h264_dpb = &dpb;

        uint64_t f1 = 0ull;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f1) == GARNET_VCN5_OK);

        /* Inject hardware wedge timeout -> session_close MUST quarantine in-flight BOs (0 unmaps/frees on them!) */
        g.force_timeout = true;
        bool done = false;
        assert(garnet_vcn5_session_query_fence(sess, f1, true, 1000000ull, &done, NULL) == GARNET_VCN5_ERR_TIMEOUT);
        const uint32_t unmaps_before = g.total_unmaps;
        const uint32_t frees_before = g.total_bo_frees;
        garnet_vcn5_session_close(sess);
        assert(g.live_conns == 0u && g.live_ctxs == 0u);
        assert(g.live_bos > 0u); /* Wedged BOs intentionally quarantined until process/fd close! */
        assert(g.total_unmaps == unmaps_before && g.total_bo_frees == frees_before); /* Zero unmap/free of wedged DMA BOs! */
        mock_grnt_destroy(&g);
    }

    /* 5d. 1920x1080 (aligned_h=1088, dst_y_pitch=1920, dst_chroma_off=1920*1080):
     *     verify dpbLumaAlignedSize >= dpbLumaPitch*1088 (garnet_vcn_ring.cpp:929), ZERO UV row shift,
     *     ZERO stride shear, AND oversized frame fails closed against DPB BO bounds! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.write_mock_decode_pixels = true;
        g.mock_luma_byte = 0xABu;
        g.mock_chroma_byte = 0xCDu;
        const struct garnet_vcn5_transport xport = make_mock_transport(&g);

        uint8_t seq_obu[64], seq_payload[64], key_obu[96];
        size_t seq_payload_len = 0u;
        assert(test_build_av1_seq_obu(seq_obu, sizeof(seq_obu), 1920u, 1080u, false,
                                      seq_payload, &seq_payload_len) > 0u);
        const size_t key_len = test_build_av1_frame_obu(key_obu, sizeof(key_obu), true, 0u, 1920u, 1080u);
        struct garnet_vt_av1_parameters av1_params;
        struct garnet_vt_av1_dpb av1_dpb;
        memset(&av1_dpb, 0, sizeof(av1_dpb));
        assert(garnet_vt_av1_parse_sequence(&av1_params, seq_payload, seq_payload_len) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_AV1, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 1920u, .height = 1080u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        const size_t dst_y_bytes = 1920u * 1080u;
        const size_t dst_uv_bytes = 1920u * 540u;
        uint8_t *dst_buf = (uint8_t *)calloc(1u, dst_y_bytes + dst_uv_bytes);
        assert(dst_buf != NULL);

        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.bitstream = key_obu; job.bitstream_bytes = key_len;
        job.width = 1920u; job.height = 1080u;
        job.output_buf = dst_buf;
        job.output_buf_bytes = dst_y_bytes + dst_uv_bytes;
        job.output_y_pitch = 1920u;
        job.output_uv_pitch = 1920u;
        job.output_chroma_offset = (uint32_t)dst_y_bytes;
        job.av1_params = &av1_params;
        job.av1_dpb = &av1_dpb;

        uint64_t f1 = 0ull;
        bool done = false;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f1) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f1, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);

        /* Verify Tier-2 DPB message enforces garnet_vcn_ring.cpp:929 (dpbLumaAlignedSize >= pitch * 1088)! */
        const rvcn_dec_message_dynamic_dpb_t2_t *dpb_t2 =
            (const rvcn_dec_message_dynamic_dpb_t2_t *)(g.last_dec_msg + 260u);
        assert(dpb_t2->dpbLumaPitch == 2048u && dpb_t2->dpbLumaAlignedHeight == 1088u);
        assert(dpb_t2->dpbLumaAlignedSize >= dpb_t2->dpbLumaPitch * 1088u);

        /* Verify row-by-row copy produced exact 1920x1080 Y (0xAB) and UV at 1920*1080 (0xCD) with 0 shift! */
        assert(dst_buf[0] == 0xABu && dst_buf[1919] == 0xABu);
        assert(dst_buf[1920u * 1079u] == 0xABu && dst_buf[1920u * 1079u + 1919u] == 0xABu);
        assert(dst_buf[dst_y_bytes] == 0xCDu && dst_buf[dst_y_bytes + 1919u] == 0xCDu);
        assert(dst_buf[dst_y_bytes + 1920u * 539u + 1919u] == 0xCDu);

        job.output_buf_bytes--;
        dst_buf[0] = 0x37;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f1) == GARNET_VCN5_ERR_INVALID_ARG);
        assert(f1 == 0 && dst_buf[0] == 0x37);
        job.output_buf_bytes++;

        /* Oversized dynamic frame exceeding DPB BO capacity must fail closed! */
        job.width = 3840u; job.height = 2160u;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f1) == GARNET_VCN5_ERR_UNSUPPORTED_PROFILE);

        free(dst_buf);
        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    puts("PASS 5/10 AppleGVA lockSurface + 1080p row-copy writeback, close-drain & timeout BO quarantine");
}

/* ---------- Suite 6: GARNET_VCN_NATIVE Default ON vs =0 Kill-Switch & ABI v2.0 Gate ---------- */

static void test_suite6_killswitch_and_abi_v2_gate(void) {
    assert(garnet_vcn5_native_env_enabled(NULL) == true);
    assert(garnet_vcn5_native_env_enabled("") == true);
    assert(garnet_vcn5_native_env_enabled("1") == true);
    assert(garnet_vcn5_native_env_enabled("true") == true);
    assert(garnet_vcn5_native_env_enabled("0") == false);
    assert(garnet_vcn5_native_env_enabled("false") == false);
    assert(garnet_vcn5_native_env_enabled("OFF") == false);
    assert(garnet_vcn5_native_env_enabled("no") == false);

    /* ABI v2.0 (major=2, minor=0) passes >=15 effective minor gate; ABI 1.14 fails closed. */
    assert(garnet_vt_effective_abi_minor(2u, 0u) >= 15u);
    assert(garnet_vt_effective_abi_minor(1u, 15u) == 15u);
    assert(garnet_vt_effective_abi_minor(1u, 14u) == 14u);
    assert(garnet_vt_video_sharing(GM_PROC_OTHER, "1", NULL,
                                   garnet_vt_effective_abi_minor(2u, 0u),
                                   GM_GRNT_INFO_FLAG_VIDEO | GARNET_VT_INFO_FLAG_VT_ENABLED));
    assert(!garnet_vt_video_sharing(GM_PROC_OTHER, "1", NULL,
                                    garnet_vt_effective_abi_minor(1u, 14u),
                                    GM_GRNT_INFO_FLAG_VIDEO | GARNET_VT_INFO_FLAG_VT_ENABLED));

    struct mock_grnt g;
    mock_grnt_init(&g);
    const struct garnet_vcn5_transport xport = make_mock_transport(&g);
    garnet_vcn5_set_transport(&xport);
    mock_vk_reset();
    struct garnet_vt_device vkDev = make_mock_vk_device();

    const uint8_t *spsList[1] = { kH264Sps };
    const size_t spsSz[1] = { sizeof(kH264Sps) };
    const uint8_t *ppsList[1] = { kH264Pps };
    const size_t ppsSz[1] = { sizeof(kH264Pps) };
    struct garnet_vt_decode_config dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    dcfg.fourcc = 'avc1'; dcfg.width = 320u; dcfg.height = 180u; dcfg.bitDepth = 8u;
    dcfg.spsNals = spsList; dcfg.spsSizes = spsSz; dcfg.spsCount = 1u;
    dcfg.ppsNals = ppsList; dcfg.ppsSizes = ppsSz; dcfg.ppsCount = 1u;

    /* Default (unset) -> Native VCN 5.0 is primary! */
    unsetenv("GARNET_VCN_NATIVE");
    struct garnet_vt_decode_engine *eng = NULL;
    assert(garnet_vt_decode_engine_create(&vkDev, &dcfg, &eng) == VK_SUCCESS);
    assert(garnet_vt_decode_engine_is_native(eng) == true);
    assert(garnet_vt_decode_engine_fallback_reason(eng) == GARNET_VCN5_FALLBACK_NONE);
    garnet_vt_decode_engine_destroy(eng);
    mock_grnt_assert_no_leaks(&g);

    /* Explicit GARNET_VCN_NATIVE=0 -> kill-switch bypasses 'GRNT' completely, routes to Vulkan! */
    const uint32_t opens_before = g.open_calls;
    setenv("GARNET_VCN_NATIVE", "0", 1);
    eng = NULL;
    assert(garnet_vt_decode_engine_create(&vkDev, &dcfg, &eng) == VK_SUCCESS);
    assert(garnet_vt_decode_engine_is_native(eng) == false);
    assert(garnet_vt_decode_engine_fallback_reason(eng) == GARNET_VCN5_FALLBACK_ENV_DISABLED);
    assert(g.open_calls == opens_before); /* Zero native open calls! */
    garnet_vt_decode_engine_destroy(eng);

    /* Explicit GARNET_VCN_NATIVE=1 -> back to Native VCN 5.0 primary! */
    setenv("GARNET_VCN_NATIVE", "1", 1);
    eng = NULL;
    assert(garnet_vt_decode_engine_create(&vkDev, &dcfg, &eng) == VK_SUCCESS);
    assert(garnet_vt_decode_engine_is_native(eng) == true);
    garnet_vt_decode_engine_destroy(eng);

    unsetenv("GARNET_VCN_NATIVE");
    garnet_vcn5_set_transport(NULL);
    mock_grnt_assert_no_leaks(&g);
    mock_grnt_destroy(&g);

    puts("PASS 6/10 GARNET_VCN_NATIVE default ON vs =0 kill-switch & ABI v2.0 gate");
}

/* ---------- Suite 7: Seamless Automatic Fallback on Every Error/Cap/Profile Mode ---------- */

static void mock_surf_retain(const void *owner) { (void)owner; }
static void mock_surf_release(const void *owner) { (void)owner; }
static void *mock_surf_lock(const void *owner, bool ro) { (void)ro; return (void *)owner; }
static void mock_surf_unlock(const void *owner, bool ro) { (void)owner; (void)ro; }

static struct garnet_vt_surface make_test_nv12_surface(uint8_t *buf, uint32_t w, uint32_t h) {
    struct garnet_vt_surface s;
    memset(&s, 0, sizeof(s));
    const uint32_t pitch = (w <= 256u) ? 256u : 512u;
    s.layout.width = w;
    s.layout.height = h;
    s.layout.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    s.layout.pitch[0] = pitch;
    s.layout.pitch[1] = pitch;
    s.layout.offset[0] = 0u;
    s.layout.offset[1] = (uint64_t)pitch * h;
    s.layout.bytes = (uint64_t)pitch * h + (uint64_t)pitch * (h / 2u);
    s.base = (uintptr_t)buf;
    s.owner = buf;
    s.id = 77u;
    return s;
}

static void test_suite7_automatic_fallback_zero_leaks(void) {
    unsetenv("GARNET_VCN_NATIVE");
    void *surfBufVoid = NULL;
    assert(posix_memalign(&surfBufVoid, 4096u, 512u * 300u) == 0 && surfBufVoid != NULL);
    uint8_t *surfBuf = (uint8_t *)surfBufVoid;
    memset(surfBuf, 0, 512u * 300u);
    struct garnet_vt_surface surf = make_test_nv12_surface(surfBuf, 320u, 180u);

    const struct garnet_vt_surface_ops sops = {
        .retain = mock_surf_retain,
        .release = mock_surf_release,
        .lockSurface = mock_surf_lock,
        .unlockSurface = mock_surf_unlock,
    };

    const uint8_t *spsList[1] = { kH264Sps };
    const size_t spsSz[1] = { sizeof(kH264Sps) };
    const uint8_t *ppsList[1] = { kH264Pps };
    const size_t ppsSz[1] = { sizeof(kH264Pps) };
    struct garnet_vt_decode_config dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    dcfg.fourcc = 'avc1'; dcfg.width = 320u; dcfg.height = 180u; dcfg.bitDepth = 8u;
    dcfg.spsNals = spsList; dcfg.spsSizes = spsSz; dcfg.spsCount = 1u;
    dcfg.ppsNals = ppsList; dcfg.ppsSizes = ppsSz; dcfg.ppsCount = 1u;
    dcfg.surfaceOps = sops;

    struct garnet_vt_encode_config ecfg;
    memset(&ecfg, 0, sizeof(ecfg));
    ecfg.fourcc = 'avc1'; ecfg.width = 320u; ecfg.height = 180u; ecfg.bitDepth = 8u;
    ecfg.fpsNumerator = 30u; ecfg.fpsDenominator = 1u; ecfg.qp = 26;
    ecfg.surfaceOps = sops;

    /* 7a. Missing RDNA4N_CAP_VCN5_MULTI_SUBMIT -> seamless fallback to Vulkan Video */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.info_flags &= ~RDNA4N_CAP_VCN5_MULTI_SUBMIT;
        const struct garnet_vcn5_transport xport = make_mock_transport(&g);
        garnet_vcn5_set_transport(&xport);
        mock_vk_reset();
        struct garnet_vt_device vkDev = make_mock_vk_device();

        struct garnet_vt_decode_engine *eng = NULL;
        assert(garnet_vt_decode_engine_create(&vkDev, &dcfg, &eng) == VK_SUCCESS);
        assert(!garnet_vt_decode_engine_is_native(eng));
        assert(garnet_vt_decode_engine_fallback_reason(eng) == GARNET_VCN5_FALLBACK_NO_CAP_MULTI_SUBMIT);
        uint64_t fence = 0ull;
        struct garnet_vt_decode_submit req = { .bitstream = kH264IdrAnnexB, .bitstreamBytes = sizeof(kH264IdrAnnexB), .outputSurface = &surf };
        assert(garnet_vt_decode_engine_submit(eng, &req, &fence) == VK_SUCCESS);
        enum garnet_vt_fence_status fst = GARNET_VT_FENCE_ERROR;
        assert(garnet_vt_decode_engine_query_fence(eng, fence, true, 0u, &fst) == VK_SUCCESS && fst == GARNET_VT_FENCE_COMPLETE);
        assert(atomic_load(&vk.decodeSubmits) == 1u);
        garnet_vt_decode_engine_destroy(eng);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    /* 7b. ABI version mismatch (ABI v1 instead of v2) -> seamless fallback */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.hello_abi_override = 1u;
        const struct garnet_vcn5_transport xport = make_mock_transport(&g);
        garnet_vcn5_set_transport(&xport);
        mock_vk_reset();
        struct garnet_vt_device vkDev = make_mock_vk_device();

        struct garnet_vt_decode_engine *eng = NULL;
        assert(garnet_vt_decode_engine_create(&vkDev, &dcfg, &eng) == VK_SUCCESS);
        assert(!garnet_vt_decode_engine_is_native(eng));
        assert(garnet_vt_decode_engine_fallback_reason(eng) == GARNET_VCN5_FALLBACK_ABI_MISMATCH);
        garnet_vt_decode_engine_destroy(eng);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    /* 7c. Unsupported profile (codec disabled in fuse mask / AV1 film grain / VP9 / RGB encode) */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.codec_disable_mask = RDNA4N_VIDEO_DISABLE_AVC;
        const struct garnet_vcn5_transport xport = make_mock_transport(&g);
        garnet_vcn5_set_transport(&xport);
        mock_vk_reset();
        struct garnet_vt_device vkDev = make_mock_vk_device();

        struct garnet_vt_encode_engine *enc = NULL;
        assert(garnet_vt_encode_engine_create(&vkDev, &ecfg, &enc) == VK_SUCCESS);
        assert(!garnet_vt_encode_engine_is_native(enc));
        assert(garnet_vt_encode_engine_fallback_reason(enc) == GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE);
        garnet_vt_encode_engine_destroy(enc);

        /* Direct profile matrix checks */
        enum garnet_vcn5_fallback_reason r = GARNET_VCN5_FALLBACK_NONE;
        const struct garnet_vcn5_profile_desc vp9 = { .codec = GARNET_VCN5_CODEC_VP9, .direction = GARNET_VCN5_DIR_DECODE, .width = 1920u, .height = 1080u, .bit_depth = 8u };
        assert(!garnet_vcn5_profile_supported(&vp9, g.video_flags, 0u, &r) && r == GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE);
        const struct garnet_vcn5_profile_desc av1_grain = { .codec = GARNET_VCN5_CODEC_AV1, .direction = GARNET_VCN5_DIR_DECODE, .width = 1920u, .height = 1080u, .bit_depth = 10u, .film_grain = true };
        assert(!garnet_vcn5_profile_supported(&av1_grain, g.video_flags, 0u, &r) && r == GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE);
        const struct garnet_vcn5_profile_desc rgb_enc = { .codec = GARNET_VCN5_CODEC_H264, .direction = GARNET_VCN5_DIR_ENCODE, .width = 1920u, .height = 1080u, .bit_depth = 8u, .is_rgb_input = true };
        assert(!garnet_vcn5_profile_supported(&rgb_enc, g.video_flags, 0u, &r) && r == GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    /* 7d. Mid-stream submit error: frame 1 runs native VCN 5.0, frame 2 hits submit failure ->
     *     tears down native VCN 5.0 cleanly (0 leaks!) AND frame 2 seamlessly succeeds on Vulkan! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        /* Submit 1 = session_create, Submit 2 = frame 1 (native OK), Submit 3 = frame 2 (FAIL!) */
        g.fail_submit_after = 2;
        const struct garnet_vcn5_transport xport = make_mock_transport(&g);
        garnet_vcn5_set_transport(&xport);
        mock_vk_reset();
        struct garnet_vt_device vkDev = make_mock_vk_device();

        struct garnet_vt_decode_engine *eng = NULL;
        assert(garnet_vt_decode_engine_create(&vkDev, &dcfg, &eng) == VK_SUCCESS);
        assert(garnet_vt_decode_engine_is_native(eng) == true);

        struct garnet_vt_decode_submit req = { .bitstream = kH264IdrAnnexB, .bitstreamBytes = sizeof(kH264IdrAnnexB), .outputSurface = &surf };
        uint64_t f1 = 0ull, f2 = 0ull, f3 = 0ull;
        enum garnet_vt_fence_status fst = GARNET_VT_FENCE_ERROR;

        /* Frame 1: native VCN 5.0 (0 Vulkan submits!) */
        assert(garnet_vt_decode_engine_submit(eng, &req, &f1) == VK_SUCCESS);
        assert(garnet_vt_decode_engine_query_fence(eng, f1, true, 0u, &fst) == VK_SUCCESS && fst == GARNET_VT_FENCE_COMPLETE);
        assert(atomic_load(&vk.decodeSubmits) == 0u);
        assert(garnet_vt_decode_engine_is_native(eng) == true);

        /* Frame 2: native submit fails -> automatic seamless fallback on THIS VERY FRAME! */
        assert(garnet_vt_decode_engine_submit(eng, &req, &f2) == VK_SUCCESS);
        assert(garnet_vt_decode_engine_is_native(eng) == false);
        assert(garnet_vt_decode_engine_fallback_reason(eng) == GARNET_VCN5_FALLBACK_SUBMIT_ERROR);
        mock_grnt_assert_no_leaks(&g); /* Native BOs/ctx/conn ALREADY released to 0! */
        assert(garnet_vt_decode_engine_query_fence(eng, f2, true, 0u, &fst) == VK_SUCCESS && fst == GARNET_VT_FENCE_COMPLETE);
        assert(atomic_load(&vk.decodeSubmits) == 1u);

        /* Frame 3: stays latched on Vulkan Video seamlessly. */
        assert(garnet_vt_decode_engine_submit(eng, &req, &f3) == VK_SUCCESS);
        assert(garnet_vt_decode_engine_query_fence(eng, f3, true, 0u, &fst) == VK_SUCCESS && fst == GARNET_VT_FENCE_COMPLETE);
        assert(atomic_load(&vk.decodeSubmits) == 2u);

        garnet_vt_decode_engine_destroy(eng);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    /* 7e. Encode native primary (with prepended Annex-B SPS+PPS) + mid-stream timeout ->
     *     quarantines wedged BOs safely & seamlessly encodes subsequent frame on Vulkan! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        const struct garnet_vcn5_transport xport = make_mock_transport(&g);
        garnet_vcn5_set_transport(&xport);
        mock_vk_reset();
        struct garnet_vt_device vkDev = make_mock_vk_device();

        struct garnet_vt_encode_engine *enc = NULL;
        assert(garnet_vt_encode_engine_create(&vkDev, &ecfg, &enc) == VK_SUCCESS);
        assert(garnet_vt_encode_engine_is_native(enc) == true);

        uint8_t outBs[256];
        memset(outBs, 0, sizeof(outBs));
        struct garnet_vt_encode_submit ereq = {
            .inputSurface = &surf,
            .forceKeyframe = true,
            .outBitstream = outBs,
            .outBitstreamCapacity = sizeof(outBs),
        };
        uint64_t f1 = 0ull, f2 = 0ull, f3 = 0ull;
        enum garnet_vt_fence_status fst = GARNET_VT_FENCE_ERROR;
        size_t encBytes = 0u;

        /* Frame 1: native VCN 5.0 encode prepends SPS+PPS before IDR slice */
        assert(garnet_vt_encode_engine_submit(enc, &ereq, &f1) == VK_SUCCESS);
        assert(garnet_vt_encode_engine_query_fence(enc, f1, true, 0u, &fst, &encBytes) == VK_SUCCESS);
        assert(fst == GARNET_VT_FENCE_COMPLETE && encBytes > g.mock_encoded_bytes);
        assert(outBs[0] == 0u && outBs[1] == 0u && outBs[2] == 0u && outBs[3] == 1u && (outBs[4] & 0x1Fu) == 7u);
        assert(atomic_load(&vk.encodeSubmits) == 0u);

        /* Frame 2: inject wait timeout -> quarantines wedged BOs, closes conn/ctx, latches TIMEOUT */
        g.force_timeout = true;
        assert(garnet_vt_encode_engine_submit(enc, &ereq, &f2) == VK_SUCCESS);
        assert(garnet_vt_encode_engine_query_fence(enc, f2, true, 1000000ull, &fst, &encBytes) == VK_TIMEOUT);
        assert(fst == GARNET_VT_FENCE_ERROR);
        assert(garnet_vt_encode_engine_is_native(enc) == false);
        assert(garnet_vt_encode_engine_fallback_reason(enc) == GARNET_VCN5_FALLBACK_TIMEOUT);
        assert(g.live_conns == 0u && g.live_ctxs == 0u && g.live_bos > 0u);

        /* Frame 3: seamlessly encodes on Vulkan Video fallback! */
        assert(garnet_vt_encode_engine_submit(enc, &ereq, &f3) == VK_SUCCESS);
        assert(garnet_vt_encode_engine_query_fence(enc, f3, true, 0u, &fst, &encBytes) == VK_SUCCESS);
        assert(fst == GARNET_VT_FENCE_COMPLETE && encBytes == sizeof(vk.encodePayload));
        assert(atomic_load(&vk.encodeSubmits) == 1u);

        garnet_vt_encode_engine_destroy(enc);
        mock_grnt_destroy(&g);
    }

    garnet_vcn5_set_transport(NULL);
    free(surfBuf);

    /* Confirm encoder pixel formats (8/10-bit profile filtering, l10r when 10-bit locked), dynamic levels, 4K bitstream capacity, Unspecified color, & benign properties */
    uint32_t fmts[7];
    assert(garnet_vt_encoder_pixel_formats(GARNET_VT_CODEC_FOURCC_HEVC, false, fmts, 7u) == 4u);
    assert(fmts[0] == GARNET_VT_PIXFMT_420V && fmts[1] == GARNET_VT_PIXFMT_420F &&
           fmts[2] == GARNET_VT_PIXFMT_X420 && fmts[3] == GARNET_VT_PIXFMT_XF20);
    assert(garnet_vt_encoder_pixel_formats(GARNET_VT_CODEC_FOURCC_HEVC, true, fmts, 7u) == 5u);
    assert(fmts[4] == GARNET_VT_PIXFMT_BGRA);
    assert(garnet_vt_encoder_pixel_formats_for_depth(GARNET_VT_CODEC_FOURCC_HEVC, true, 10u, fmts, 7u) == 3u);
    assert(fmts[2] == GARNET_VT_PIXFMT_L10R);
    assert(garnet_vt_h264_level_idc_for_extent(1920u, 1080u) == 41u);
    assert(garnet_vt_h264_level_idc_for_extent(3840u, 2160u) == 51u);
    assert(garnet_vt_h264_level_idc_for_extent(7680u, 4320u) == 60u);
    assert(garnet_vt_h265_level_idc_for_extent(1920u, 1080u) == 120u);
    assert(garnet_vt_h265_level_idc_for_extent(3840u, 2160u) == 153u);
    assert(garnet_vt_h265_level_idc_for_extent(7680u, 4320u) == 180u);
    assert(garnet_vt_native_encode_bs_capacity(1920u, 1080u, 8u) == (4u << 20));
    assert(garnet_vt_native_encode_bs_capacity(3840u, 2160u, 8u) >= (8u << 20));
    assert(garnet_vt_native_encode_bs_capacity(3840u, 2160u, 10u) >= (16u << 20));
    bool spec = true; uint8_t code = 0u;
    assert(garnet_vt_color_code_policy(2, &spec, &code) && !spec && code == 2u);
    assert(garnet_vt_is_benign_encoder_property_key("CleanAperture"));
    assert(garnet_vt_is_benign_encoder_property_key("BaseLayerFrameRate"));

    puts("PASS 7/10 Automatic seamless fallback (no-cap, ABI mismatch, profile, submit err, timeout quarantine) & Stage-1 PR");
}

/* ---------- Suite 8 & 9 Helpers: Page-Aligned Buffers, AV1 Extended OBUs, H.264/HEVC Slices ---------- */

static void tbw_put_ue(struct test_bw *w, uint32_t v) {
    const uint32_t code = v + 1u;
    unsigned bits = 0u;
    for (uint32_t tmp = code; tmp > 1u; tmp >>= 1u) ++bits;
    if (bits) tbw_put(w, 0u, bits);
    tbw_put(w, code, bits + 1u);
}

static size_t test_build_av1_frame_obu_ex(uint8_t *out, size_t cap, bool key_frame, bool show_frame,
                                          uint8_t order_hint, uint8_t refresh_mask, uint8_t ref_idx,
                                          bool size_override, uint32_t width, uint32_t height) {
    struct test_bw w = {0};
    tbw_put(&w, 0u, 1u); /* show_existing_frame = 0 */
    tbw_put(&w, key_frame ? 0u : 1u, 2u); /* KEY or INTER */
    tbw_put(&w, show_frame ? 1u : 0u, 1u); /* show_frame */
    if (!show_frame) tbw_put(&w, 1u, 1u); /* showable_frame */
    if (!key_frame || !show_frame) tbw_put(&w, 0u, 1u); /* error_resilient_mode = 0 */
    tbw_put(&w, 0u, 1u); /* disable_cdf_update */
    tbw_put(&w, 0u, 1u); /* allow_screen_content_tools */
    tbw_put(&w, size_override ? 1u : 0u, 1u); /* frame_size_override_flag */
    tbw_put(&w, order_hint, 8u);
    if (!key_frame) tbw_put(&w, 7u, 3u); /* primary_ref_frame = PRIMARY_REF_NONE */
    if (!(key_frame && show_frame)) tbw_put(&w, refresh_mask, 8u);
    if (!key_frame) {
        tbw_put(&w, 0u, 1u); /* frame_refs_short_signaling */
        for (int r = 0; r < 7; ++r) tbw_put(&w, ref_idx & 7u, 3u);
        if (size_override) {
            for (int r = 0; r < 7; ++r) tbw_put(&w, 0u, 1u); /* found_ref = 0 */
        }
    }
    if (size_override) {
        tbw_put(&w, width - 1u, 14u);
        tbw_put(&w, height - 1u, 13u);
    }
    tbw_put(&w, 0u, 1u); /* render_and_frame_size_different */
    if (!key_frame) {
        tbw_put(&w, 0u, 1u); /* allow_high_precision_mv */
        tbw_put(&w, 1u, 1u); /* is_filter_switchable */
        tbw_put(&w, 0u, 1u); /* is_motion_mode_switchable */
    }
    tbw_put(&w, 0u, 1u); /* disable_frame_end_update_cdf */
    /* tiles: uniform = 1, 1x1 */
    tbw_put(&w, 1u, 1u);
    const unsigned across = (width + 63u) / 64u, down = (height + 63u) / 64u;
    if (across > 1u) tbw_put(&w, 0u, 1u);
    if (down > 1u) tbw_put(&w, 0u, 1u);
    /* quant */
    tbw_put(&w, 100u, 8u);
    tbw_put(&w, 0u, 1u); tbw_put(&w, 0u, 1u); tbw_put(&w, 0u, 1u);
    tbw_put(&w, 0u, 1u); /* using_qmatrix */
    tbw_put(&w, 0u, 1u); /* segmentation_enabled */
    tbw_put(&w, 0u, 1u); /* delta_q_present */
    /* loop filter */
    tbw_put(&w, 0u, 6u); tbw_put(&w, 0u, 6u);
    tbw_put(&w, 0u, 3u); /* sharpness */
    tbw_put(&w, 0u, 1u); /* loop_filter_delta_enabled */
    tbw_put(&w, 0u, 1u); /* tx_mode = largest */
    if (!key_frame) tbw_put(&w, 0u, 1u); /* reference_select */
    tbw_put(&w, 0u, 1u); /* reduced_tx_set */
    if (!key_frame) {
        for (int r = 0; r < 7; ++r) tbw_put(&w, 0u, 1u); /* identity global motion */
    }
    while (w.bits & 7u) tbw_put(&w, 0u, 1u);
    tbw_put(&w, 0x11u, 8u);
    tbw_put(&w, 0x22u, 8u);
    tbw_put(&w, 0x33u, 8u);
    tbw_put(&w, 0x44u, 8u);
    const size_t pLen = w.bits / 8u;
    assert(pLen < 128u && pLen + 2u <= cap);
    out[0] = (6u << 3) | 0x02u; /* OBU_FRAME + has_size */
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    return pLen + 2u;
}

static size_t test_build_av1_show_existing_obu(uint8_t *out, size_t cap, uint8_t frame_to_show_idx) {
    struct test_bw w = {0};
    tbw_put(&w, 1u, 1u); /* show_existing_frame = 1 */
    tbw_put(&w, frame_to_show_idx & 7u, 3u);
    tbw_rbsp_trailing(&w);
    const size_t pLen = w.bits / 8u;
    assert(pLen < 128u && pLen + 2u <= cap);
    out[0] = (3u << 3) | 0x02u; /* OBU_FRAME_HEADER + has_size */
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    return pLen + 2u;
}

static size_t test_build_h264_annexb_slice(uint8_t *out, size_t cap, uint8_t nal_ref_idc, uint8_t nal_type,
                                           uint32_t slice_type, uint32_t pps_id,
                                           uint32_t frame_num, uint32_t log2_max_fn,
                                           uint32_t idr_pic_id, uint32_t poc_lsb, uint32_t log2_max_poc) {
    struct test_bw w = {0};
    tbw_put_ue(&w, 0u); /* first_mb_in_slice */
    tbw_put_ue(&w, slice_type); /* 0=P, 1=B, 2=I */
    tbw_put_ue(&w, pps_id);
    tbw_put(&w, frame_num, log2_max_fn);
    if (nal_type == 5u) tbw_put_ue(&w, idr_pic_id);
    tbw_put(&w, poc_lsb, log2_max_poc);
    if (slice_type == 1u) tbw_put(&w, 0u, 1u); /* direct_spatial_mv_pred_flag */
    if (slice_type == 0u || slice_type == 1u) tbw_put(&w, 0u, 1u); /* num_ref_idx_active_override_flag */
    if (slice_type == 0u || slice_type == 1u) {
        tbw_put(&w, 0u, 1u); /* ref_pic_list_modification_flag_l0 */
        if (slice_type == 1u) tbw_put(&w, 0u, 1u); /* ref_pic_list_modification_flag_l1 */
    }
    if (nal_ref_idc != 0u) {
        if (nal_type == 5u) {
            tbw_put(&w, 0u, 1u); /* no_output_of_prior_pics_flag */
            tbw_put(&w, 0u, 1u); /* long_term_reference_flag */
        } else {
            tbw_put(&w, 0u, 1u); /* adaptive_ref_pic_marking_mode_flag */
        }
    }
    tbw_put(&w, 1u, 1u);
    while (w.bits & 7u) tbw_put(&w, 0u, 1u);
    const size_t rbspLen = w.bits / 8u;
    assert(5u + rbspLen <= cap);
    out[0] = 0u; out[1] = 0u; out[2] = 0u; out[3] = 1u;
    out[4] = (uint8_t)(((nal_ref_idc & 3u) << 5) | (nal_type & 0x1Fu));
    memcpy(out + 5, w.data, rbspLen);
    return 5u + rbspLen;
}

static size_t test_build_hevc_annexb_slice(uint8_t *out, size_t cap, uint8_t nal_type, uint32_t pps_id,
                                           uint32_t slice_type, uint32_t poc_lsb,
                                           uint32_t num_neg, const uint32_t *neg_deltas,
                                           uint32_t num_pos, const uint32_t *pos_deltas) {
    struct test_bw w = {0};
    tbw_put(&w, 1u, 1u); /* first_slice_segment_in_pic_flag */
    if (nal_type >= 16u && nal_type <= 23u) tbw_put(&w, 0u, 1u); /* no_output_of_prior_pics_flag */
    tbw_put_ue(&w, pps_id);
    tbw_put_ue(&w, slice_type); /* 0=B, 1=P, 2=I */
    if (nal_type != 19u && nal_type != 20u) {
        tbw_put(&w, poc_lsb, 8u); /* log2_max_pic_order_cnt_lsb = 8 */
        tbw_put(&w, 0u, 1u); /* short_term_ref_pic_set_sps_flag = 0 (inline ST RPS) */
        tbw_put(&w, 0u, 1u); /* inter_ref_pic_set_prediction_flag = 0 (since num_st_rps > 0) */
        tbw_put_ue(&w, num_neg);
        tbw_put_ue(&w, num_pos);
        for (uint32_t i = 0u; i < num_neg; ++i) {
            tbw_put_ue(&w, neg_deltas[i] - 1u);
            tbw_put(&w, 1u, 1u); /* used_by_curr_pic_s0_flag */
        }
        for (uint32_t i = 0u; i < num_pos; ++i) {
            tbw_put_ue(&w, pos_deltas[i] - 1u);
            tbw_put(&w, 1u, 1u); /* used_by_curr_pic_s1_flag */
        }
    }
    tbw_rbsp_trailing(&w);
    const size_t rbspLen = w.bits / 8u;
    assert(6u + rbspLen <= cap);
    out[0] = 0u; out[1] = 0u; out[2] = 0u; out[3] = 1u;
    out[4] = (uint8_t)((nal_type & 0x3Fu) << 1);
    out[5] = 0x01u; /* nuh_temporal_id_plus1 = 1 */
    memcpy(out + 6, w.data, rbspLen);
    return 6u + rbspLen;
}

struct zc_spy_owner {
    uint8_t *buf;
    uint32_t lock_calls;
    uint32_t unlock_calls;
    uint32_t release_calls;
};

static void zc_spy_retain(const void *owner) { (void)owner; }
static void zc_spy_release(const void *owner) {
    struct zc_spy_owner *o = (struct zc_spy_owner *)owner;
    if (o) o->release_calls++;
}
static void *zc_spy_lock(const void *owner, bool readOnly) {
    (void)readOnly;
    struct zc_spy_owner *o = (struct zc_spy_owner *)owner;
    if (!o) return NULL;
    o->lock_calls++;
    return o->buf;
}
static void zc_spy_unlock(const void *owner, bool readOnly) {
    (void)readOnly;
    struct zc_spy_owner *o = (struct zc_spy_owner *)owner;
    if (o) o->unlock_calls++;
}

static void *alloc_page_aligned(size_t bytes) {
    void *ptr = NULL;
    assert(posix_memalign(&ptr, 4096u, bytes) == 0 && ptr != NULL);
    memset(ptr, 0, bytes);
    return ptr;
}

/* ---------- Suite 8: Zero-CPU BO_IMPORT_HOST Direct VCN & SDMA Writeback (NV12/P010), Fallback & Kill-Switch ---------- */

static void test_suite8_zero_copy_writeback_and_fallbacks(void) {
    /* 8a. Direct VCN DT zero-CPU writeback (NV12 320x192 via garnet_vt_decode_engine):
     *     lockSurface MUST NOT be called; pixels written directly by VCN into imported host surface! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.write_mock_decode_pixels = true;
        g.mock_luma_byte = 0x5Au;
        g.mock_chroma_byte = 0xA5u;
        const struct garnet_vcn5_transport xport = make_mock_transport_zc(&g);
        garnet_vcn5_set_transport(&xport);

        uint8_t param_buf[256];
        const size_t param_len = garnet_vcn5_serialize_h264_sps_pps(
            NULL, 320u, 192u, 100u, 41u, true, false, param_buf, sizeof(param_buf));
        const uint8_t *nals[4]; size_t sizes[4];
        assert(split_annexb_nals(param_buf, param_len, nals, sizes) == 2u);
        uint8_t slice_buf[64];
        const size_t slice_len = test_build_h264_annexb_slice(
            slice_buf, sizeof(slice_buf), 3u, 5u, 2u, 0u, 0u, 8u, 1u, 0u, 8u);

        const size_t surf_bytes = (512u * 192u + 512u * 96u + 4095u) & ~(size_t)4095u;
        uint8_t *surf_buf = (uint8_t *)alloc_page_aligned(surf_bytes);
        struct zc_spy_owner spy = { .buf = surf_buf };

        const uint8_t *spsArr[1] = { nals[0] }; size_t spsSz[1] = { sizes[0] };
        const uint8_t *ppsArr[1] = { nals[1] }; size_t ppsSz[1] = { sizes[1] };
        struct garnet_vt_decode_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.fourcc = 'avc1'; cfg.width = 320u; cfg.height = 192u; cfg.bitDepth = 8u;
        cfg.spsNals = spsArr; cfg.spsSizes = spsSz; cfg.spsCount = 1u;
        cfg.ppsNals = ppsArr; cfg.ppsSizes = ppsSz; cfg.ppsCount = 1u;
        cfg.surfaceOps.retain = zc_spy_retain;
        cfg.surfaceOps.release = zc_spy_release;
        cfg.surfaceOps.lockSurface = zc_spy_lock;
        cfg.surfaceOps.unlockSurface = zc_spy_unlock;

        struct garnet_vt_decode_engine *eng = NULL;
        assert(garnet_vt_decode_engine_create(NULL, &cfg, &eng) == VK_SUCCESS);
        assert(garnet_vt_decode_engine_is_native(eng));

        struct garnet_vt_surface surf;
        memset(&surf, 0, sizeof(surf));
        surf.owner = &spy;
        surf.base = (uintptr_t)surf_buf;
        surf.layout.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        surf.layout.width = 320u; surf.layout.height = 192u;
        surf.layout.bytes = surf_bytes;
        surf.layout.pitch[0] = 512u; surf.layout.pitch[1] = 512u;
        surf.layout.offset[0] = 0u; surf.layout.offset[1] = 512u * 192u;

        struct garnet_vt_decode_submit req;
        memset(&req, 0, sizeof(req));
        req.bitstream = slice_buf; req.bitstreamBytes = slice_len;
        req.outputSurface = &surf;
        uint64_t fence = 0ull;
        enum garnet_vt_fence_status fst = GARNET_VT_FENCE_ERROR;
        assert(garnet_vt_decode_engine_submit(eng, &req, &fence) == VK_SUCCESS);
        assert(garnet_vt_decode_engine_query_fence(eng, fence, true, 0u, &fst) == VK_SUCCESS &&
               fst == GARNET_VT_FENCE_COMPLETE);

        assert(spy.lock_calls == 0u && spy.unlock_calls == 0u && spy.release_calls == 1u);
        assert(g.host_import_calls == 1u && g.sdma_submits == 0u);
        assert(surf_buf[0] == 0x5Au && surf_buf[191u * 512u + 319u] == 0x5Au);
        assert(surf_buf[512u * 192u] == 0xA5u && surf_buf[512u * 192u + 95u * 512u + 319u] == 0xA5u);

        garnet_vt_decode_engine_destroy(eng);
        mock_grnt_assert_no_leaks(&g);
        free(surf_buf);
        mock_grnt_destroy(&g);
        garnet_vcn5_set_transport(NULL);
    }

    /* 8b. Direct VCN DT zero-CPU writeback for 10-bit P010 HEVC (320x192, 2-byte samples)! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.write_mock_decode_pixels = true;
        g.mock_luma_byte = 0x3Cu;
        g.mock_chroma_byte = 0xC3u;
        const struct garnet_vcn5_transport xport = make_mock_transport_zc(&g);

        uint8_t param_buf[256];
        const size_t param_len = garnet_vcn5_serialize_hevc_vps_sps_pps(
            NULL, 320u, 192u, 10u, 120u, false, param_buf, sizeof(param_buf));
        const uint8_t *nals[4]; size_t sizes[4];
        assert(split_annexb_nals(param_buf, param_len, nals, sizes) == 3u);
        struct garnet_vt_h265_parameters h265_params;
        struct garnet_vt_h265_dpb h265_dpb;
        memset(&h265_dpb, 0, sizeof(h265_dpb));
        assert(garnet_vt_h265_parameters_init(&h265_params, nals, sizes) == VK_SUCCESS);
        h265_params.spsBufferings[0].max_dec_pic_buffering_minus1[0] = 3u;

        uint8_t slice_buf[64];
        const size_t slice_len = test_build_hevc_annexb_slice(
            slice_buf, sizeof(slice_buf), 19u, 0u, 2u, 0u, 0u, NULL, 0u, NULL);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_HEVC, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 192u, .bit_depth = 10u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        const uint32_t pitch_bytes = 1024u; /* 512 P010 samples * 2 B, 256B-aligned */
        const size_t uv_off = (size_t)pitch_bytes * 192u;
        const size_t surf_bytes = (uv_off + (size_t)pitch_bytes * 96u + 4095u) & ~(size_t)4095u;
        uint8_t *surf_buf = (uint8_t *)alloc_page_aligned(surf_bytes);

        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.bitstream = slice_buf; job.bitstream_bytes = slice_len;
        job.width = 320u; job.height = 192u;
        job.zero_copy_host_base = surf_buf;
        job.zero_copy_host_bytes = surf_bytes;
        job.output_y_pitch = pitch_bytes;
        job.output_uv_pitch = pitch_bytes;
        job.output_chroma_offset = (uint32_t)uv_off;
        job.h265_params = &h265_params;
        job.h265_dpb = &h265_dpb;

        uint64_t f1 = 0ull; bool done = false;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f1) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f1, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);

        struct garnet_vcn5_stats stats;
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(stats.total_zero_copy_direct == 1u && stats.total_zero_copy_sdma == 0u &&
               stats.total_cpu_copy_fallbacks == 0u);
        assert(surf_buf[0] == 0x3Cu && surf_buf[uv_off - 1u] == 0x3Cu);
        assert(surf_buf[uv_off] == 0xC3u && surf_buf[uv_off + 95u * pitch_bytes + 639u] == 0xC3u);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        free(surf_buf);
        mock_grnt_destroy(&g);
    }

    /* 8c. 1920x1080 H.264 (coded_h=1088 > IOSurface visible_h=1080): automatically downgrades from
     *     Direct VCN DT to SDMA Zero-CPU Linear Copy (0 lockSurface calls, exact row 0..1079 & UV parity)! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.write_mock_decode_pixels = true;
        g.mock_luma_byte = 0x77u;
        g.mock_chroma_byte = 0x88u;
        const struct garnet_vcn5_transport xport = make_mock_transport_zc(&g);

        uint8_t param_buf[256];
        const size_t param_len = garnet_vcn5_serialize_h264_sps_pps(
            NULL, 1920u, 1080u, 100u, 41u, true, false, param_buf, sizeof(param_buf));
        const uint8_t *nals[4]; size_t sizes[4];
        assert(split_annexb_nals(param_buf, param_len, nals, sizes) == 2u);
        struct garnet_vt_h264_parameters h264_params;
        struct garnet_vt_h264_dpb h264_dpb;
        memset(&h264_dpb, 0, sizeof(h264_dpb));
        assert(garnet_vt_h264_parameters_init(&h264_params, nals[0], sizes[0], nals[1], sizes[1]) == VK_SUCCESS);

        uint8_t slice_buf[64];
        const size_t slice_len = test_build_h264_annexb_slice(
            slice_buf, sizeof(slice_buf), 3u, 5u, 2u, 0u, 0u, 8u, 1u, 0u, 8u);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_H264, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 1920u, .height = 1080u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        const uint32_t iosurf_pitch = 2048u;
        const size_t iosurf_uv_off = (size_t)iosurf_pitch * 1080u; /* < 2048*1088 coded_h! */
        const size_t iosurf_bytes = (iosurf_uv_off + (size_t)iosurf_pitch * 540u + 4095u) & ~(size_t)4095u;
        uint8_t *surf_buf = (uint8_t *)alloc_page_aligned(iosurf_bytes);

        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.bitstream = slice_buf; job.bitstream_bytes = slice_len;
        job.width = 1920u; job.height = 1080u;
        job.zero_copy_host_base = surf_buf;
        job.zero_copy_host_bytes = iosurf_bytes;
        job.output_y_pitch = iosurf_pitch;
        job.output_uv_pitch = iosurf_pitch;
        job.output_chroma_offset = (uint32_t)iosurf_uv_off;
        job.h264_params = &h264_params;
        job.h264_dpb = &h264_dpb;

        uint64_t f1 = 0ull; bool done = false;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f1) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f1, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);

        struct garnet_vcn5_stats stats;
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(stats.total_zero_copy_direct == 0u && stats.total_zero_copy_sdma == 1u &&
               stats.total_cpu_copy_fallbacks == 0u);
        assert(g.sdma_submits == 1u && g.sdma_copy_packets >= 2u);
        assert(surf_buf[0] == 0x77u && surf_buf[1079u * iosurf_pitch + 1919u] == 0x77u);
        assert(surf_buf[iosurf_uv_off] == 0x88u && surf_buf[iosurf_uv_off + 539u * iosurf_pitch + 1919u] == 0x88u);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        free(surf_buf);
        mock_grnt_destroy(&g);
    }

    /* 8d. Fail-closed fallbacks: import refused, unaligned host buffer, GARNET_VCN_ZERO_COPY=0 kill-switch,
     *     SDMA submit failure fallback, and SDMA wait timeout quarantine! */
    assert(garnet_vcn5_zero_copy_env_enabled(NULL) == true);
    assert(garnet_vcn5_zero_copy_env_enabled("") == true);
    assert(garnet_vcn5_zero_copy_env_enabled("1") == true);
    assert(garnet_vcn5_zero_copy_env_enabled("0") == false);
    assert(garnet_vcn5_zero_copy_env_enabled("false") == false);
    assert(garnet_vcn5_zero_copy_env_enabled("OFF") == false);
    assert(garnet_vcn5_zero_copy_env_enabled("no") == false);

    {
        uint8_t param_buf[256];
        const size_t param_len = garnet_vcn5_serialize_h264_sps_pps(
            NULL, 320u, 192u, 100u, 41u, true, false, param_buf, sizeof(param_buf));
        const uint8_t *nals[4]; size_t sizes[4];
        assert(split_annexb_nals(param_buf, param_len, nals, sizes) == 2u);
        struct garnet_vt_h264_parameters h264_params;
        assert(garnet_vt_h264_parameters_init(&h264_params, nals[0], sizes[0], nals[1], sizes[1]) == VK_SUCCESS);
        uint8_t slice_buf[64];
        const size_t slice_len = test_build_h264_annexb_slice(
            slice_buf, sizeof(slice_buf), 3u, 5u, 2u, 0u, 0u, 8u, 1u, 0u, 8u);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_H264, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 192u, .bit_depth = 8u,
        };
        const size_t surf_bytes = (512u * 192u + 512u * 96u + 4095u) & ~(size_t)4095u;
        uint8_t *surf_buf = (uint8_t *)alloc_page_aligned(surf_bytes + 4096u);

        /* Subcase 1: bo_import_host refused -> clean CPU row-copy fallback */
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.write_mock_decode_pixels = true;
        g.mock_luma_byte = 0x22u; g.mock_chroma_byte = 0x99u;
        g.fail_host_import = true;
        const struct garnet_vcn5_transport xport = make_mock_transport_zc(&g);
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        struct garnet_vt_h264_dpb dpb;
        memset(&dpb, 0, sizeof(dpb));
        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.bitstream = slice_buf; job.bitstream_bytes = slice_len;
        job.width = 320u; job.height = 192u;
        job.output_buf = surf_buf; job.output_buf_bytes = surf_bytes;
        job.zero_copy_host_base = surf_buf; job.zero_copy_host_bytes = surf_bytes;
        job.output_y_pitch = 512u; job.output_uv_pitch = 512u;
        job.output_chroma_offset = 512u * 192u;
        job.h264_params = &h264_params; job.h264_dpb = &dpb;

        uint64_t f = 0ull; bool done = false;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        struct garnet_vcn5_stats stats;
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(g.host_import_calls == 1u && stats.total_cpu_copy_fallbacks == 1u &&
               stats.total_zero_copy_direct == 0u && surf_buf[0] == 0x22u && surf_buf[512u * 192u] == 0x99u);

        /* Subcase 2: unaligned host pointer (+64B) -> skips host import, CPU fallback */
        g.fail_host_import = false;
        g.host_import_calls = 0u;
        memset(surf_buf, 0, surf_bytes + 4096u);
        job.output_buf = surf_buf + 64u;
        job.zero_copy_host_base = surf_buf + 64u;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(g.host_import_calls == 0u && stats.total_cpu_copy_fallbacks == 2u &&
               surf_buf[64u] == 0x22u && surf_buf[64u + 512u * 192u] == 0x99u);

        /* Subcase 3: GARNET_VCN_ZERO_COPY=0 kill-switch -> skips host import even on page-aligned buffer */
        setenv("GARNET_VCN_ZERO_COPY", "0", 1);
        job.output_buf = surf_buf;
        job.zero_copy_host_base = surf_buf;
        memset(surf_buf, 0, surf_bytes);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        unsetenv("GARNET_VCN_ZERO_COPY");
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(g.host_import_calls == 0u && stats.total_cpu_copy_fallbacks == 3u && surf_buf[0] == 0x22u);

        /* Subcase 4: SDMA submit failure (unaligned stride 384B forces SDMA) -> clean CPU fallback! */
        g.fail_sdma_submit = true;
        job.output_y_pitch = 384u; job.output_uv_pitch = 384u;
        job.output_chroma_offset = 384u * 192u;
        memset(surf_buf, 0, surf_bytes);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(g.host_import_calls == 1u && stats.total_cpu_copy_fallbacks == 4u &&
               surf_buf[0] == 0x22u && surf_buf[384u * 192u] == 0x99u);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);

        /* Subcase 5: SDMA wait timeout -> poisons session & quarantines imported + SDMA IB BOs! */
        g.fail_sdma_submit = false;
        g.force_sdma_timeout = true;
        sess = NULL;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, 1000000ull, &done, NULL) == GARNET_VCN5_ERR_TIMEOUT);
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(stats.quarantined_bos >= 2u);
        garnet_vcn5_session_close(sess);
        assert(g.live_conns == 0u && g.live_ctxs == 0u && g.live_bos >= 2u);

        free(surf_buf);
        mock_grnt_destroy(&g);
    }

    puts("PASS 8/10 Zero-CPU BO_IMPORT_HOST direct VCN & SDMA writeback (NV12/P010), fallback, kill-switch & quarantine");
}

/* ---------- Suite 9: Multi-IDR AV1 DPB, show_existing_frame, AV1 Tier-3, H.264/HEVC B-Frames & Dynamic Resize ---------- */

static void test_suite9_multi_idr_av1_dpb_bframes_and_resize(void) {
    /* 9a. Multi-IDR AV1 inter-frame sequence: IDR1 -> INTER1 -> INTER2 -> IDR2 -> INTER3 */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        const struct garnet_vcn5_transport xport = make_mock_transport_zc(&g);

        uint8_t seq_obu[64], seq_payload[64];
        size_t seq_payload_len = 0u;
        assert(test_build_av1_seq_obu(seq_obu, sizeof(seq_obu), 320u, 180u, false,
                                      seq_payload, &seq_payload_len) > 0u);
        struct garnet_vt_av1_parameters av1_params;
        struct garnet_vt_av1_dpb av1_dpb;
        memset(&av1_dpb, 0, sizeof(av1_dpb));
        assert(garnet_vt_av1_parse_sequence(&av1_params, seq_payload, seq_payload_len) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_AV1, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        uint8_t fbuf[128];
        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.width = 320u; job.height = 180u;
        job.av1_params = &av1_params; job.av1_dpb = &av1_dpb;
        uint64_t f = 0ull; bool done = false;

        /* IDR1 -> slot 0 */
        job.bitstream = fbuf;
        job.bitstream_bytes = test_build_av1_frame_obu_ex(fbuf, sizeof(fbuf), true, true, 0u, 0xffu, 0u, false, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        const rvcn_dec_message_av1_t *av1 = (const rvcn_dec_message_av1_t *)(g.last_dec_msg + 428u);
        assert(av1->curr_pic_idx == 0u && av1->frame_refs[0] == 0x7fu);

        /* INTER1 (refresh slot 0 logical -> physical 1, refs slot 0) */
        job.bitstream_bytes = test_build_av1_frame_obu_ex(fbuf, sizeof(fbuf), false, true, 1u, 0x01u, 0u, false, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(av1->curr_pic_idx == 1u && av1->frame_refs[0] == 0u);

        /* INTER2 (refresh logical 1 -> physical 2, refs logical 0 = physical 1) */
        job.bitstream_bytes = test_build_av1_frame_obu_ex(fbuf, sizeof(fbuf), false, true, 2u, 0x02u, 0u, false, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(av1->curr_pic_idx == 2u && av1->frame_refs[0] == 1u);

        /* IDR2 -> MUST reset DPB cleanly to slot 0 and clear stale slots[1..8]! */
        job.bitstream_bytes = test_build_av1_frame_obu_ex(fbuf, sizeof(fbuf), true, true, 0u, 0xffu, 0u, false, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(av1->curr_pic_idx == 0u && av1->frame_refs[0] == 0x7fu);
        assert(av1_dpb.slots[0].valid == true);
        for (uint32_t s = 1u; s < 9u; ++s) assert(av1_dpb.slots[s].valid == false);

        /* INTER3 after IDR2 -> physical 1 referencing ONLY slot 0! */
        job.bitstream_bytes = test_build_av1_frame_obu_ex(fbuf, sizeof(fbuf), false, true, 1u, 0x01u, 0u, false, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(av1->curr_pic_idx == 1u && av1->frame_refs[0] == 0u);
        uint16_t seen = (uint16_t)(1u << av1->curr_pic_idx);
        for (uint32_t i = 0u; i < 8u; ++i) {
            assert(av1->ref_frame_map[i] < 9u && !(seen & (1u << av1->ref_frame_map[i])));
            seen |= (uint16_t)(1u << av1->ref_frame_map[i]);
        }
        assert(seen == 0x1FFu);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    /* 9b. AV1 hidden altref (!showFrame) + show_existing_frame (SDMA zero-CPU output from DPB slot)
     *     + multi-frame TU (hidden + shown in one submission)! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.write_mock_decode_pixels = true;
        g.mock_luma_byte = 0x61u; g.mock_chroma_byte = 0x16u;
        const struct garnet_vcn5_transport xport = make_mock_transport_zc(&g);

        uint8_t seq_obu[64], seq_payload[64];
        size_t seq_payload_len = 0u;
        assert(test_build_av1_seq_obu(seq_obu, sizeof(seq_obu), 320u, 180u, false,
                                      seq_payload, &seq_payload_len) > 0u);
        struct garnet_vt_av1_parameters av1_params;
        struct garnet_vt_av1_dpb av1_dpb;
        memset(&av1_dpb, 0, sizeof(av1_dpb));
        assert(garnet_vt_av1_parse_sequence(&av1_params, seq_payload, seq_payload_len) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_AV1, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        const size_t surf_bytes = (512u * 180u + 512u * 90u + 4095u) & ~(size_t)4095u;
        uint8_t *surf_buf = (uint8_t *)alloc_page_aligned(surf_bytes);
        uint8_t tu_buf[256];
        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.width = 320u; job.height = 180u;
        job.av1_params = &av1_params; job.av1_dpb = &av1_dpb;
        uint64_t f = 0ull; bool done = false;

        /* KEY (slot 0) */
        job.bitstream = tu_buf;
        job.bitstream_bytes = test_build_av1_frame_obu_ex(tu_buf, sizeof(tu_buf), true, true, 0u, 0xffu, 0u, false, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);

        /* Hidden altref (!show_frame, refresh logical slot 7 -> physical slot 1) with distinct pixel pattern */
        g.mock_luma_byte = 0xE1u; g.mock_chroma_byte = 0x1Eu;
        job.bitstream_bytes = test_build_av1_frame_obu_ex(tu_buf, sizeof(tu_buf), false, false, 4u, 0x80u, 0u, false, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        const rvcn_dec_message_av1_t *av1 = (const rvcn_dec_message_av1_t *)(g.last_dec_msg + 428u);
        assert((av1->frame_header_flags & (1u << RDECODE_FRAME_HDR_INFO_AV1_SHOW_FRAME_SHIFT)) == 0u);

        /* show_existing_frame(logical 7 -> physical slot 1): SDMA copies directly from DPB slot 1 to surf_buf! */
        job.bitstream_bytes = test_build_av1_show_existing_obu(tu_buf, sizeof(tu_buf), 7u);
        job.zero_copy_host_base = surf_buf;
        job.zero_copy_host_bytes = surf_bytes;
        job.output_y_pitch = 512u; job.output_uv_pitch = 512u;
        job.output_chroma_offset = 512u * 180u;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(surf_buf[0] == 0xE1u && surf_buf[512u * 180u] == 0x1Eu);
        struct garnet_vcn5_stats stats;
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(stats.total_zero_copy_sdma == 1u);

        /* Multi-frame TU: hidden altref (logical 6) + shown inter frame in a single bitstream submission */
        size_t p1 = test_build_av1_frame_obu_ex(tu_buf, sizeof(tu_buf), false, false, 6u, 0x40u, 0u, false, 320u, 180u);
        size_t p2 = test_build_av1_frame_obu_ex(tu_buf + p1, sizeof(tu_buf) - p1, false, true, 5u, 0x01u, 6u, false, 320u, 180u);
        g.mock_luma_byte = 0xB4u; g.mock_chroma_byte = 0x4Bu;
        memset(surf_buf, 0, surf_bytes);
        job.bitstream_bytes = p1 + p2;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(surf_buf[0] == 0xB4u && surf_buf[512u * 180u] == 0x4Bu);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        free(surf_buf);
        mock_grnt_destroy(&g);
    }

    /* 9c. AV1 Tier-3 (UNIFIED_DT + RDECODE_IB_PARAM_DYNAMIC_REFLIST_BUFFER 0xC) KEY + INTER + SDMA copy! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.write_mock_decode_pixels = true;
        g.mock_luma_byte = 0xD1u; g.mock_chroma_byte = 0x1Du;
        const struct garnet_vcn5_transport xport = make_mock_transport_zc(&g);

        uint8_t seq_obu[64], seq_payload[64], fbuf[128];
        size_t seq_payload_len = 0u;
        assert(test_build_av1_seq_obu(seq_obu, sizeof(seq_obu), 320u, 180u, false,
                                      seq_payload, &seq_payload_len) > 0u);
        struct garnet_vt_av1_parameters av1_params;
        struct garnet_vt_av1_dpb av1_dpb;
        memset(&av1_dpb, 0, sizeof(av1_dpb));
        assert(garnet_vt_av1_parse_sequence(&av1_params, seq_payload, seq_payload_len) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_AV1, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        const size_t surf_bytes = (512u * 180u + 512u * 90u + 4095u) & ~(size_t)4095u;
        uint8_t *surf_buf = (uint8_t *)alloc_page_aligned(surf_bytes);
        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.width = 320u; job.height = 180u;
        job.zero_copy_host_base = surf_buf; job.zero_copy_host_bytes = surf_bytes;
        job.output_y_pitch = 512u; job.output_uv_pitch = 512u;
        job.output_chroma_offset = 512u * 180u;
        job.av1_tier3 = true;
        job.av1_params = &av1_params; job.av1_dpb = &av1_dpb;

        /* KEY frame: 180 is not multiple of 16 -> Tier-3 uses UNIFIED_DT retainsTarget (0 reflist entries) + SDMA! */
        uint64_t f = 0ull; bool done = false;
        job.bitstream = fbuf;
        job.bitstream_bytes = test_build_av1_frame_obu_ex(fbuf, sizeof(fbuf), true, true, 0u, 0xffu, 0u, false, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(g.last_ib_words[6] == GARNET_VCN5_DEC_FLAG_AV1_TIER3);
        assert(g.last_dec_msg_bytes == GARNET_VCN5_DEC_MSG_AV1_T3_BYTES);
        assert(g.last_ib_words[40] == RDECODE_IB_PARAM_DYNAMIC_REFLIST_BUFFER);
        assert(g.last_ib_words[42] == 0u); /* retainsTarget KEY: 0 prior refs */
        assert(surf_buf[0] == 0xD1u && surf_buf[512u * 180u] == 0x1Du);

        /* INTER frame: Tier-3 reflist has 1 entry (slot 0) + UNIFIED_DT retainsTarget into slot 1 + SDMA! */
        job.bitstream_bytes = test_build_av1_frame_obu_ex(fbuf, sizeof(fbuf), false, true, 1u, 0x01u, 0u, false, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(g.last_ib_words[42] == 1u && g.last_ib_words[43] == 0u); /* slot 0 in reflist */

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        free(surf_buf);
        mock_grnt_destroy(&g);
    }

    /* 9d. H.264 & HEVC B-frame reordering (I POC=0 -> P POC=4 -> B non-ref POC=2 -> P POC=8 -> IDR2 POC=0) */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        const struct garnet_vcn5_transport xport = make_mock_transport_zc(&g);

        /* H.264 B-frame reorder */
        uint8_t h264_ps[256];
        struct garnet_vt_h264_encoder h264_enc;
        memset(&h264_enc, 0, sizeof(h264_enc));
        h264_enc.sps.profile_idc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
        h264_enc.sps.level_idc = STD_VIDEO_H264_LEVEL_IDC_4_1;
        h264_enc.sps.log2_max_frame_num_minus4 = 4u;
        h264_enc.sps.log2_max_pic_order_cnt_lsb_minus4 = 4u;
        h264_enc.sps.max_num_ref_frames = 4u;
        h264_enc.sps.pic_width_in_mbs_minus1 = 19u;
        h264_enc.sps.pic_height_in_map_units_minus1 = 11u;
        h264_enc.pps.flags.entropy_coding_mode_flag = 1u;
        const size_t h264_ps_len = garnet_vcn5_serialize_h264_sps_pps(
            &h264_enc, 320u, 192u, 100u, 41u, true, false, h264_ps, sizeof(h264_ps));
        const uint8_t *nals[4]; size_t sizes[4];
        assert(split_annexb_nals(h264_ps, h264_ps_len, nals, sizes) == 2u);
        struct garnet_vt_h264_parameters h264_params;
        struct garnet_vt_h264_dpb h264_dpb;
        memset(&h264_dpb, 0, sizeof(h264_dpb));
        assert(garnet_vt_h264_parameters_init(&h264_params, nals[0], sizes[0], nals[1], sizes[1]) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc h264_prof = {
            .codec = GARNET_VCN5_CODEC_H264, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 192u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&h264_prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        uint8_t sb[64];
        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.width = 320u; job.height = 192u;
        job.h264_params = &h264_params; job.h264_dpb = &h264_dpb;
        uint64_t f = 0ull; bool done = false;
        const rvcn_dec_message_avc_t *avc = (const rvcn_dec_message_avc_t *)(g.last_dec_msg + 428u);

        /* IDR (fn=0, poc=0) */
        job.bitstream = sb;
        job.bitstream_bytes = test_build_h264_annexb_slice(sb, sizeof(sb), 3u, 5u, 2u, 0u, 0u, 8u, 1u, 0u, 8u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(avc->decoded_pic_idx == 0u && avc->curr_pic_ref_frame_num == 0u);

        /* P (fn=1, poc=4) */
        job.bitstream_bytes = test_build_h264_annexb_slice(sb, sizeof(sb), 2u, 1u, 0u, 0u, 1u, 8u, 0u, 4u, 8u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(avc->decoded_pic_idx == 1u && avc->curr_pic_ref_frame_num == 1u && avc->ref_frame_list[0] == 0u);

        /* Non-ref B (nal_ref_idc=0, fn=2, poc=2) -> sees BOTH POC 0 & POC 4, does NOT pollute DPB! */
        job.bitstream_bytes = test_build_h264_annexb_slice(sb, sizeof(sb), 0u, 1u, 1u, 0u, 2u, 8u, 0u, 2u, 8u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(avc->curr_pic_ref_frame_num == 2u && avc->curr_field_order_cnt_list[0] == 2);
        assert((h264_dpb.active & (1u << avc->decoded_pic_idx)) == 0u);

        /* IDR2 (fn=0, poc=0) -> clears stale DPB slots */
        job.bitstream_bytes = test_build_h264_annexb_slice(sb, sizeof(sb), 3u, 5u, 2u, 0u, 0u, 8u, 2u, 0u, 8u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(avc->decoded_pic_idx == 0u && avc->curr_pic_ref_frame_num == 0u);
        assert(h264_dpb.active == 1u);
        for (uint32_t s = 1u; s < 17u; ++s) {
            assert(h264_dpb.references[s].FrameNum == 0u && h264_dpb.references[s].PicOrderCnt[0] == 0);
        }
        garnet_vcn5_session_close(sess);

        /* HEVC B-frame reorder (IDR POC=0 -> P POC=4 -> B non-ref POC=2 referencing -2 & +2 -> IDR2 POC=0) */
        uint8_t hevc_ps[256];
        const size_t hevc_ps_len = garnet_vcn5_serialize_hevc_vps_sps_pps(
            NULL, 320u, 192u, 8u, 120u, false, hevc_ps, sizeof(hevc_ps));
        assert(split_annexb_nals(hevc_ps, hevc_ps_len, nals, sizes) == 3u);
        struct garnet_vt_h265_parameters h265_params;
        struct garnet_vt_h265_dpb h265_dpb;
        memset(&h265_dpb, 0, sizeof(h265_dpb));
        assert(garnet_vt_h265_parameters_init(&h265_params, nals, sizes) == VK_SUCCESS);
        h265_params.spsBufferings[0].max_dec_pic_buffering_minus1[0] = 3u;

        const struct garnet_vcn5_profile_desc hevc_prof = {
            .codec = GARNET_VCN5_CODEC_HEVC, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 192u, .bit_depth = 8u,
        };
        sess = NULL;
        assert(garnet_vcn5_session_open(&hevc_prof, &xport, &sess, &reason) == GARNET_VCN5_OK);
        memset(&job, 0, sizeof(job));
        job.width = 320u; job.height = 192u;
        job.h265_params = &h265_params; job.h265_dpb = &h265_dpb;
        const rvcn_dec_message_hevc_t *hevc = (const rvcn_dec_message_hevc_t *)(g.last_dec_msg + 428u);

        /* IDR POC=0 */
        job.bitstream = sb;
        job.bitstream_bytes = test_build_hevc_annexb_slice(sb, sizeof(sb), 19u, 0u, 2u, 0u, 0u, NULL, 0u, NULL);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(hevc->curr_idx == 0u && hevc->curr_poc == 0);

        /* P POC=4 referencing POC=0 (-4) */
        const uint32_t d4[1] = { 4u };
        job.bitstream_bytes = test_build_hevc_annexb_slice(sb, sizeof(sb), 1u, 0u, 1u, 4u, 1u, d4, 0u, NULL);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(hevc->curr_idx == 1u && hevc->curr_poc == 4 && hevc->ref_pic_set_st_curr_before[0] == 0u);

        /* Non-ref B (nal_type=0 TRAIL_N) POC=2 referencing POC=0 (-2) and POC=4 (+2)! */
        const uint32_t d2[1] = { 2u };
        job.bitstream_bytes = test_build_hevc_annexb_slice(sb, sizeof(sb), 0u, 0u, 0u, 2u, 1u, d2, 1u, d2);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(hevc->curr_poc == 2 && hevc->isNonRef == 1u &&
               hevc->ref_pic_set_st_curr_before[0] != 0xffu &&
               hevc->ref_pic_set_st_curr_after[0] != 0xffu);

        /* IDR2 POC=0 clears stale HEVC slots */
        job.bitstream_bytes = test_build_hevc_annexb_slice(sb, sizeof(sb), 19u, 0u, 2u, 0u, 0u, NULL, 0u, NULL);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(hevc->curr_idx == 0u && h265_dpb.active == 1u);
        for (uint32_t s = 1u; s < 16u; ++s) assert(h265_dpb.references[s].PicOrderCntVal == 0);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    /* 9e. Mid-stream dynamic resolution changes: AV1 downsize (preserving fixed session DPB geometry)
     *     AND AV1/H.264 upsize (draining, destroying old session, reallocating DPB, 0 leaks)! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        const struct garnet_vcn5_transport xport = make_mock_transport_zc(&g);

        uint8_t seq320[64], seq320p[64], seq640[64], seq640p[64], fbuf[256];
        size_t seq320_plen = 0u, seq640_plen = 0u;
        const size_t seq320_len = test_build_av1_seq_obu(seq320, sizeof(seq320), 320u, 180u, false, seq320p, &seq320_plen);
        const size_t seq640_len = test_build_av1_seq_obu(seq640, sizeof(seq640), 640u, 360u, false, seq640p, &seq640_plen);
        (void)seq320_len;
        struct garnet_vt_av1_parameters av1_params;
        struct garnet_vt_av1_dpb av1_dpb;
        memset(&av1_dpb, 0, sizeof(av1_dpb));
        assert(garnet_vt_av1_parse_sequence(&av1_params, seq320p, seq320_plen) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_AV1, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason reason = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &reason) == GARNET_VCN5_OK);

        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.width = 320u; job.height = 180u;
        job.av1_params = &av1_params; job.av1_dpb = &av1_dpb;
        uint64_t f = 0ull; bool done = false;

        /* 320x180 KEY */
        job.bitstream = fbuf;
        job.bitstream_bytes = test_build_av1_frame_obu_ex(fbuf, sizeof(fbuf), true, true, 0u, 0xffu, 0u, false, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);

        /* Mid-stream UPSIZE via in-band OBU_SEQUENCE_HEADER (320x180 -> 640x360) + KEY frame! */
        memcpy(fbuf, seq640, seq640_len);
        const size_t key640_len = test_build_av1_frame_obu_ex(
            fbuf + seq640_len, sizeof(fbuf) - seq640_len, true, true, 0u, 0xffu, 0u, false, 640u, 360u);
        job.width = 640u; job.height = 360u;
        job.bitstream_bytes = seq640_len + key640_len;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        const rvcn_dec_message_decode_t *dec = (const rvcn_dec_message_decode_t *)(g.last_dec_msg + 72u);
        assert(dec->width_in_samples == 640u && dec->height_in_samples == 360u);
        const uint32_t dpb_pitch_640 = dec->db_pitch;
        const uint32_t dpb_h_640 = dec->db_aligned_height;
        assert(dpb_pitch_640 == 768u && dpb_h_640 == 384u);

        /* Update caller params to 640x360 and submit a mid-stream RPR DOWNSIZE (320x180 inter frame):
         * DPB geometry MUST remain fixed at 768x384 so existing 640x360 references stay valid! */
        assert(garnet_vt_av1_parse_sequence(&av1_params, seq640p, seq640_plen) == VK_SUCCESS);
        job.width = 320u; job.height = 180u;
        job.bitstream_bytes = test_build_av1_frame_obu_ex(fbuf, sizeof(fbuf), false, true, 1u, 0x01u, 0u, true, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(dec->width_in_samples == 320u && dec->height_in_samples == 180u);
        assert(dec->db_pitch == dpb_pitch_640 && dec->db_aligned_height == dpb_h_640);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        mock_grnt_destroy(&g);
    }

    puts("PASS 9/10 Multi-IDR AV1 DPB, show_existing_frame, AV1 Tier-3, H.264/HEVC B-frames & dynamic resolution changes");
}

/* ---------- Suite 10: VCN 5.0 Tier-2 256B_2D DPB + 64-Row Align, 4K NV12 Import Rounding & AV1 Tier-3/show_existing ---------- */

struct show_existing_cb_spy {
    uint8_t *dst;
    uint32_t y_stride;
    uint32_t uv_stride;
    size_t chroma_off;
    uint32_t calls;
};

static bool show_existing_copy_cb(void *cb_ctx, const uint8_t *src_plane,
                                  uint32_t width, uint32_t height,
                                  uint32_t y_pitch, uint32_t uv_pitch,
                                  uint32_t chroma_offset, uint32_t bit_depth) {
    struct show_existing_cb_spy *spy = (struct show_existing_cb_spy *)cb_ctx;
    assert(spy && spy->dst && src_plane);
    const uint32_t sample_bytes = (bit_depth >= 10u) ? 2u : 1u;
    const uint32_t y_row_bytes = width * sample_bytes;
    const uint32_t uv_row_bytes = ((width + 1u) / 2u) * 2u * sample_bytes;
    const uint32_t uv_rows = (height + 1u) / 2u;
    for (uint32_t r = 0u; r < height; ++r) {
        memcpy(spy->dst + (size_t)r * spy->y_stride,
               src_plane + (size_t)r * y_pitch * sample_bytes, y_row_bytes);
    }
    for (uint32_t r = 0u; r < uv_rows; ++r) {
        memcpy(spy->dst + spy->chroma_off + (size_t)r * spy->uv_stride,
               src_plane + chroma_offset + (size_t)r * uv_pitch * 2u * sample_bytes, uv_row_bytes);
    }
    spy->calls++;
    return true;
}

static void test_suite10_dpb_swizzle_4k_import_and_av1_tier3_show_existing(void) {
    /* 10a. 4K H.264 (8-bit NV12) & 4K HEVC (10-bit P010):
     *      - Tier-2 message sets db_swizzle_mode == RDECODE_VCN5_256B_D, dt_swizzle_mode == RDECODE_SW_MODE_LINEAR,
     *        dpbLumaAlignedHeight == 2176 (64-row align), dpbChromaAlignedHeight == 1088.
     *      - 4K NV12 host import size 0xBDD800 (3840*2160*3/2, % 4096 == 2048) rounds cleanly to 0xBDE000! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.write_mock_decode_pixels = true;
        g.mock_luma_byte = 0x42u;
        g.mock_chroma_byte = 0x84u;
        const struct garnet_vcn5_transport xport = make_mock_transport_zc(&g);

        /* Direct garnet_vcn5_bo_import_host rounding + overflow/alignment guards */
        struct garnet_vcn5_client *cli = NULL;
        enum garnet_vcn5_fallback_reason fb = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_client_open(&xport, &cli, &fb) == GARNET_VCN5_OK);
        const size_t nv12_4k_exact = 3840u * 2160u + 3840u * 1080u; /* 0xBDD800 */
        const size_t nv12_4k_aligned = 0xBDE000u;
        assert(nv12_4k_exact == 0xBDD800u && (nv12_4k_exact & 4095u) == 2048u);
        uint8_t *surf_4k = (uint8_t *)alloc_page_aligned(nv12_4k_aligned);
        struct garnet_vcn5_bo imp;
        assert(garnet_vcn5_bo_import_host(cli, (uint64_t)(uintptr_t)surf_4k, nv12_4k_exact,
                                          RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE,
                                          &imp) == GARNET_VCN5_OK);
        assert(imp.active && imp.size == nv12_4k_aligned && g.last_host_import_size == nv12_4k_aligned);
        garnet_vcn5_bo_free(cli, &imp);
        /* Unaligned host_va, zero size, and overflow size must still fail closed */
        assert(garnet_vcn5_bo_import_host(cli, (uint64_t)(uintptr_t)surf_4k + 64ull, nv12_4k_exact,
                                          RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE,
                                          &imp) == GARNET_VCN5_ERR_INVALID_ARG);
        assert(garnet_vcn5_bo_import_host(cli, (uint64_t)(uintptr_t)surf_4k, 0ull,
                                          RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE,
                                          &imp) == GARNET_VCN5_ERR_INVALID_ARG);
        assert(garnet_vcn5_bo_import_host(cli, (uint64_t)(uintptr_t)surf_4k, UINT64_MAX - 16ull,
                                          RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE,
                                          &imp) == GARNET_VCN5_ERR_INVALID_ARG);
        garnet_vcn5_client_close(cli);
        mock_grnt_assert_no_leaks(&g);

        /* 4K H.264 Tier-2 decode with exact 0xBDD800 NV12 IOSurface size */
        uint8_t h264_ps[256];
        const size_t h264_ps_len = garnet_vcn5_serialize_h264_sps_pps(
            NULL, 3840u, 2160u, 100u, 51u, true, false, h264_ps, sizeof(h264_ps));
        const uint8_t *nals[4]; size_t sizes[4];
        assert(split_annexb_nals(h264_ps, h264_ps_len, nals, sizes) == 2u);
        struct garnet_vt_h264_parameters h264_params;
        struct garnet_vt_h264_dpb h264_dpb;
        memset(&h264_dpb, 0, sizeof(h264_dpb));
        assert(garnet_vt_h264_parameters_init(&h264_params, nals[0], sizes[0], nals[1], sizes[1]) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc h264_prof = {
            .codec = GARNET_VCN5_CODEC_H264, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 3840u, .height = 2160u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        assert(garnet_vcn5_session_open(&h264_prof, &xport, &sess, &fb) == GARNET_VCN5_OK);

        uint8_t sb[64];
        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.bitstream = sb;
        job.bitstream_bytes = test_build_h264_annexb_slice(sb, sizeof(sb), 3u, 5u, 2u, 0u, 0u, 8u, 1u, 0u, 8u);
        job.width = 3840u; job.height = 2160u;
        job.zero_copy_host_base = surf_4k;
        job.zero_copy_host_bytes = nv12_4k_exact; /* 0xBDD800 -> rounded to 0xBDE000! */
        job.output_y_pitch = 3840u;
        job.output_uv_pitch = 3840u;
        job.output_chroma_offset = 3840u * 2160u;
        job.h264_params = &h264_params; job.h264_dpb = &h264_dpb;

        g.host_import_calls = 0u;
        g.last_host_import_size = 0ull;
        uint64_t f = 0ull; bool done = false;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);

        const rvcn_dec_message_decode_t *dec = (const rvcn_dec_message_decode_t *)(g.last_dec_msg + 72u);
        const rvcn_dec_message_dynamic_dpb_t2_t *dpb_t2 =
            (const rvcn_dec_message_dynamic_dpb_t2_t *)(g.last_dec_msg + 260u);
        assert(dec->db_swizzle_mode == RDECODE_VCN5_256B_D);
        assert(dec->dt_swizzle_mode == RDECODE_SW_MODE_LINEAR);
        assert(dec->db_aligned_height == 2176u);
        assert(dpb_t2->dpbLumaPitch == 3840u && dpb_t2->dpbLumaAlignedHeight == 2176u);
        assert(dpb_t2->dpbChromaPitch == 1920u && dpb_t2->dpbChromaAlignedHeight == 1088u);
        assert(dpb_t2->dpbLumaAlignedSize == 3840u * 2176u);
        assert(dpb_t2->dpbChromaAlignedSize == 3840u * 1088u);
        assert(g.host_import_calls == 1u && g.last_host_import_size == nv12_4k_aligned);
        struct garnet_vcn5_stats stats;
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(stats.total_zero_copy_direct == 1u && stats.total_cpu_copy_fallbacks == 0u);
        assert(surf_4k[0] == 0x42u && surf_4k[3840u * 2160u] == 0x84u);
        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);

        /* 4K HEVC 10-bit Tier-2 decode: verify 256B_D swizzle & 2176 height alignment */
        uint8_t hevc_ps[256];
        const size_t hevc_ps_len = garnet_vcn5_serialize_hevc_vps_sps_pps(
            NULL, 3840u, 2160u, 10u, 150u, false, hevc_ps, sizeof(hevc_ps));
        assert(split_annexb_nals(hevc_ps, hevc_ps_len, nals, sizes) == 3u);
        struct garnet_vt_h265_parameters h265_params;
        struct garnet_vt_h265_dpb h265_dpb;
        memset(&h265_dpb, 0, sizeof(h265_dpb));
        assert(garnet_vt_h265_parameters_init(&h265_params, nals, sizes) == VK_SUCCESS);
        h265_params.spsBufferings[0].max_dec_pic_buffering_minus1[0] = 3u;

        const struct garnet_vcn5_profile_desc hevc_prof = {
            .codec = GARNET_VCN5_CODEC_HEVC, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 3840u, .height = 2160u, .bit_depth = 10u,
        };
        sess = NULL;
        assert(garnet_vcn5_session_open(&hevc_prof, &xport, &sess, &fb) == GARNET_VCN5_OK);
        memset(&job, 0, sizeof(job));
        job.bitstream = sb;
        job.bitstream_bytes = test_build_hevc_annexb_slice(sb, sizeof(sb), 19u, 0u, 2u, 0u, 0u, NULL, 0u, NULL);
        job.width = 3840u; job.height = 2160u;
        job.h265_params = &h265_params; job.h265_dpb = &h265_dpb;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(dec->db_swizzle_mode == RDECODE_VCN5_256B_D);
        assert(dec->dt_swizzle_mode == RDECODE_SW_MODE_LINEAR);
        assert(dpb_t2->dpbLumaPitch == 3840u && dpb_t2->dpbLumaAlignedHeight == 2176u);
        assert(dpb_t2->dpbChromaPitch == 1920u && dpb_t2->dpbChromaAlignedHeight == 1088u);
        assert(dpb_t2->dpbLumaAlignedSize == 3840u * 2176u * 2u);
        assert(dpb_t2->dpbChromaAlignedSize == 3840u * 1088u * 2u);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        free(surf_4k);
        mock_grnt_destroy(&g);
    }

    /* 10b. AV1 Tier-3 (refresh_frame_flags != 0): ALWAYS decodes directly into dpb_vas[setupSlot]
     *      and omits setupSlot from the dynamic reflist across ZC_DIRECT-eligible, ZC_SDMA, and ZC_NONE! */
    {
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.write_mock_decode_pixels = true;
        const struct garnet_vcn5_transport xport = make_mock_transport_zc(&g);

        /* 320x192 (height % 16 == 0, pitch 512 % 256 == 0 -> eligible for ZC_DIRECT if allowed!) */
        uint8_t seq_obu[64], seq_payload[64], fbuf[128];
        size_t seq_payload_len = 0u;
        assert(test_build_av1_seq_obu(seq_obu, sizeof(seq_obu), 320u, 192u, false,
                                      seq_payload, &seq_payload_len) > 0u);
        struct garnet_vt_av1_parameters av1_params;
        struct garnet_vt_av1_dpb av1_dpb;
        memset(&av1_dpb, 0, sizeof(av1_dpb));
        assert(garnet_vt_av1_parse_sequence(&av1_params, seq_payload, seq_payload_len) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_AV1, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 192u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason fb = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &fb) == GARNET_VCN5_OK);

        const size_t surf_bytes = (512u * 192u + 512u * 96u + 4095u) & ~(size_t)4095u;
        uint8_t *surf_buf = (uint8_t *)alloc_page_aligned(surf_bytes);
        struct garnet_vcn5_decode_job job;
        uint64_t f = 0ull; bool done = false;

        /* Case 1: ZC_DIRECT-eligible IOSurface (512x192) -> MUST NOT decode into imported_bo;
         * MUST decode into dpb_vas[0], omit slot 0 from reflist, and SDMA-copy to surf_buf! */
        g.mock_luma_byte = 0xA1u; g.mock_chroma_byte = 0x1Au;
        memset(surf_buf, 0, surf_bytes);
        memset(&job, 0, sizeof(job));
        job.bitstream = fbuf;
        job.bitstream_bytes = test_build_av1_frame_obu_ex(fbuf, sizeof(fbuf), true, true, 0u, 0xffu, 0u, false, 320u, 192u);
        job.width = 320u; job.height = 192u;
        job.zero_copy_host_base = surf_buf; job.zero_copy_host_bytes = surf_bytes;
        job.output_y_pitch = 512u; job.output_uv_pitch = 512u;
        job.output_chroma_offset = 512u * 192u;
        job.av1_tier3 = true;
        job.av1_params = &av1_params; job.av1_dpb = &av1_dpb;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        const uint64_t slot0_va = ((uint64_t)g.last_ib_words[11] << 32) | g.last_ib_words[12];
        assert(g.last_ib_words[6] == GARNET_VCN5_DEC_FLAG_AV1_TIER3);
        assert(g.last_ib_words[40] == RDECODE_IB_PARAM_DYNAMIC_REFLIST_BUFFER);
        assert(g.last_ib_words[42] == 0u); /* setupSlot 0 omitted from reflist! */
        assert(g.last_sdma_src_va == slot0_va);
        assert(surf_buf[0] == 0xA1u && surf_buf[512u * 192u] == 0x1Au);
        struct garnet_vcn5_stats stats;
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(stats.total_zero_copy_direct == 0u && stats.total_zero_copy_sdma == 1u);

        /* Case 2: ZC_SDMA (unaligned output pitch 384B) INTER frame refreshing slot 1:
         * reflist contains ONLY slot 0 with exact VA == slot0_va (proving KEY decoded into dpb_vas[0]!),
         * and excludes setupSlot 1! */
        g.mock_luma_byte = 0xB2u; g.mock_chroma_byte = 0x2Bu;
        memset(surf_buf, 0, surf_bytes);
        job.bitstream_bytes = test_build_av1_frame_obu_ex(fbuf, sizeof(fbuf), false, true, 1u, 0x01u, 0u, false, 320u, 192u);
        job.output_y_pitch = 384u; job.output_uv_pitch = 384u;
        job.output_chroma_offset = 384u * 192u;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        const uint64_t slot1_va = ((uint64_t)g.last_ib_words[11] << 32) | g.last_ib_words[12];
        assert(slot1_va != slot0_va);
        assert(g.last_ib_words[42] == 1u);
        assert(g.last_ib_words[43] == 0u); /* ONLY slot 0 in reflist; setupSlot 1 omitted! */
        const uint64_t ref0_va = ((uint64_t)g.last_ib_words[47] << 32) | g.last_ib_words[48];
        assert(ref0_va == slot0_va);
        assert(g.last_sdma_src_va == slot1_va);
        assert(surf_buf[0] == 0xB2u && surf_buf[384u * 192u] == 0x2Bu);

        /* Case 3: ZC_NONE (GARNET_VCN_ZERO_COPY=0, output_buf only) INTER frame refreshing slot 2:
         * STILL decodes into dpb_vas[2] (omitting slot 2 from reflist), then stages via SDMA -> target_bo -> CPU! */
        setenv("GARNET_VCN_ZERO_COPY", "0", 1);
        g.mock_luma_byte = 0xC3u; g.mock_chroma_byte = 0x3Cu;
        memset(surf_buf, 0, surf_bytes);
        job.bitstream_bytes = test_build_av1_frame_obu_ex(fbuf, sizeof(fbuf), false, true, 2u, 0x02u, 0u, false, 320u, 192u);
        job.zero_copy_host_base = NULL; job.zero_copy_host_bytes = 0u;
        job.output_buf = surf_buf; job.output_buf_bytes = surf_bytes;
        job.output_y_pitch = 512u; job.output_uv_pitch = 512u;
        job.output_chroma_offset = 512u * 192u;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        unsetenv("GARNET_VCN_ZERO_COPY");
        const uint64_t slot2_va = ((uint64_t)g.last_ib_words[11] << 32) | g.last_ib_words[12];
        assert(slot2_va != slot0_va && slot2_va != slot1_va);
        const uint32_t ref_cnt = g.last_ib_words[42];
        assert(ref_cnt == 2u);
        for (uint32_t r = 0u; r < ref_cnt; ++r) {
            assert(g.last_ib_words[43u + r * 16u] != 2u); /* setupSlot 2 MUST be excluded! */
        }
        assert(g.last_sdma_src_va == slot2_va);
        assert(surf_buf[0] == 0xC3u && surf_buf[512u * 192u] == 0x3Cu);
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(stats.total_cpu_copy_fallbacks == 1u);

        /* Direct payload builder guard: AV1 Tier-3 with refresh_frame_flags != 0 MUST reject
         * a target_va != dpb_slot_vas[setupSlot] (never allow silent dual-write assumption). */
        {
            struct garnet_vt_av1_dpb fresh_dpb;
            memset(&fresh_dpb, 0, sizeof(fresh_dpb));
            const size_t key_len = test_build_av1_frame_obu_ex(
                fbuf, sizeof(fbuf), true, true, 0u, 0xffu, 0u, false, 320u, 192u);
            struct garnet_vt_av1_native_plan kplan;
            VkExtent2D ext = { 320u, 192u };
            assert(garnet_vt_av1_plan_frame(&av1_params, fbuf, key_len, ext, &fresh_dpb, &kplan) == VK_SUCCESS);
            const struct garnet_vcn5_dec_surface_desc sd = {
                .db_y_pitch = 512u, .db_uv_pitch = 256u, .db_aligned_height = 192u,
                .db_luma_bytes = 512u * 192u, .db_chroma_bytes = 512u * 96u,
                .dt_y_pitch = 512u, .dt_uv_pitch = 256u,
                .dt_chroma_offset = 512u * 192u, .dt_target_bytes = 512u * 288u,
            };
            uint64_t dummy_dpb[9];
            for (uint32_t i = 0u; i < 9u; ++i) dummy_dpb[i] = 0x20000000ull + (uint64_t)i * 0x100000ull;
            uint32_t ib_w[256];
            uint32_t ib_dw = 0u;
            uint8_t msg_b[4096];
            uint8_t tbl_b[24576];
            assert(!garnet_vcn5_build_av1_dec_payload_from_plan(
                &kplan, key_len, 1u, 8u, true, &sd,
                0x10000000ull, 0x30000000ull /* != dummy_dpb[0] */,
                0x11000000ull, 0x12000000ull, 0x11000000ull + GARNET_VCN5_SESSION_CTX_BYTES,
                GARNET_VCN5_DEC_AV1_CTX_BYTES, 0x13000000ull, dummy_dpb,
                ib_w, 256u, &ib_dw, msg_b, sizeof(msg_b), tbl_b, sizeof(tbl_b)));
            assert(garnet_vcn5_build_av1_dec_payload_from_plan(
                &kplan, key_len, 1u, 8u, true, &sd,
                0x10000000ull, dummy_dpb[kplan.setupSlot],
                0x11000000ull, 0x12000000ull, 0x11000000ull + GARNET_VCN5_SESSION_CTX_BYTES,
                GARNET_VCN5_DEC_AV1_CTX_BYTES, 0x13000000ull, dummy_dpb,
                ib_w, 256u, &ib_dw, msg_b, sizeof(msg_b), tbl_b, sizeof(tbl_b)));
            assert(ib_w[42] == 0u);
        }

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        free(surf_buf);
        mock_grnt_destroy(&g);
    }

    /* 10c. AV1 show_existing_frame with VRAM DPB (cpu_ptr == NULL) in BOTH Tier-3 and Tier-2:
     *      - ZC=1 (including non-page-aligned surface size rounded up to 4 KiB) via SDMA -> imported
     *      - ZC=0 (GARNET_VCN_ZERO_COPY=0) via SDMA -> target_bo -> CPU memcpy AND copy_output_cb
     *      - Tier-2 copies untiled linear shadow pixels (NOT 256B_2D tiled DPB bytes!)
     *      - NEVER fails with GARNET_VCN5_ERR_UNSUPPORTED_PROFILE! */
    for (int tier_mode = 0; tier_mode < 2; ++tier_mode) {
        const bool use_t3 = (tier_mode == 1);
        struct mock_grnt g;
        mock_grnt_init(&g);
        g.write_mock_decode_pixels = true;
        const struct garnet_vcn5_transport xport = make_mock_transport_zc(&g);

        uint8_t seq_obu[64], seq_payload[64], tu_buf[256];
        size_t seq_payload_len = 0u;
        assert(test_build_av1_seq_obu(seq_obu, sizeof(seq_obu), 320u, 180u, false,
                                      seq_payload, &seq_payload_len) > 0u);
        struct garnet_vt_av1_parameters av1_params;
        struct garnet_vt_av1_dpb av1_dpb;
        memset(&av1_dpb, 0, sizeof(av1_dpb));
        assert(garnet_vt_av1_parse_sequence(&av1_params, seq_payload, seq_payload_len) == VK_SUCCESS);

        const struct garnet_vcn5_profile_desc prof = {
            .codec = GARNET_VCN5_CODEC_AV1, .direction = GARNET_VCN5_DIR_DECODE,
            .width = 320u, .height = 180u, .bit_depth = 8u,
        };
        struct garnet_vcn5_session *sess = NULL;
        enum garnet_vcn5_fallback_reason fb = GARNET_VCN5_FALLBACK_NONE;
        assert(garnet_vcn5_session_open(&prof, &xport, &sess, &fb) == GARNET_VCN5_OK);

        /* Non-page-multiple IOSurface exact size (512*180 + 512*90 = 138240 = 0x21C00, % 4096 == 3072) */
        const size_t exact_bytes = 512u * 180u + 512u * 90u;
        const size_t alloc_bytes = (exact_bytes + 4095u) & ~(size_t)4095u;
        assert((exact_bytes & 4095u) != 0u);
        uint8_t *surf_buf = (uint8_t *)alloc_page_aligned(alloc_bytes);

        struct garnet_vcn5_decode_job job;
        memset(&job, 0, sizeof(job));
        job.bitstream = tu_buf;
        job.width = 320u; job.height = 180u;
        job.av1_tier3 = use_t3;
        job.av1_params = &av1_params; job.av1_dpb = &av1_dpb;
        uint64_t f = 0ull; bool done = false;

        /* KEY (slot 0) */
        g.mock_luma_byte = 0x51u; g.mock_chroma_byte = 0x15u;
        job.bitstream_bytes = test_build_av1_frame_obu_ex(tu_buf, sizeof(tu_buf), true, true, 0u, 0xffu, 0u, false, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);

        /* Hidden altref (!show_frame, refresh logical 7 -> physical slot 1, in VRAM with cpu_ptr == NULL!) */
        g.mock_luma_byte = 0x7Au; g.mock_chroma_byte = 0xA7u;
        job.bitstream_bytes = test_build_av1_frame_obu_ex(tu_buf, sizeof(tu_buf), false, false, 4u, 0x80u, 0u, false, 320u, 180u);
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(g.vram_bo_allocs >= 9u); /* DPB slots live in VRAM (cpu_ptr == NULL)! */

        /* show_existing_frame with ZC=1 (rounded host import -> SDMA copy directly into surf_buf) */
        memset(surf_buf, 0, alloc_bytes);
        job.bitstream_bytes = test_build_av1_show_existing_obu(tu_buf, sizeof(tu_buf), 7u);
        job.zero_copy_host_base = surf_buf;
        job.zero_copy_host_bytes = exact_bytes;
        job.output_y_pitch = 512u; job.output_uv_pitch = 512u;
        job.output_chroma_offset = 512u * 180u;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        /* Under Tier-2, tiled DPB has 0x7A^0xFF = 0x85; receiving exact 0x7A proves linear shadow copy! */
        assert(surf_buf[0] == 0x7Au && surf_buf[512u * 180u] == 0xA7u);
        assert(g.last_host_import_size == alloc_bytes);
        struct garnet_vcn5_stats stats;
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(stats.total_zero_copy_sdma == 1u && stats.total_cpu_copy_fallbacks == 0u);

        /* show_existing_frame with GARNET_VCN_ZERO_COPY=0 (output_buf): SDMA -> target_bo -> CPU memcpy! */
        setenv("GARNET_VCN_ZERO_COPY", "0", 1);
        memset(surf_buf, 0, alloc_bytes);
        job.output_buf = surf_buf;
        job.output_buf_bytes = exact_bytes;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        assert(surf_buf[0] == 0x7Au && surf_buf[512u * 180u] == 0xA7u);
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(stats.total_cpu_copy_fallbacks == 1u);

        /* show_existing_frame with GARNET_VCN_ZERO_COPY=0 (copy_output_cb, matching macOS VT decoder): */
        memset(surf_buf, 0, alloc_bytes);
        struct show_existing_cb_spy spy = {
            .dst = surf_buf, .y_stride = 512u, .uv_stride = 512u, .chroma_off = 512u * 180u, .calls = 0u,
        };
        job.output_buf = NULL; job.output_buf_bytes = 0u;
        job.copy_output_cb = show_existing_copy_cb;
        job.copy_output_ctx = &spy;
        assert(garnet_vcn5_session_submit_decode(sess, &job, &f) == GARNET_VCN5_OK);
        assert(garnet_vcn5_session_query_fence(sess, f, true, GARNET_VCN5_DEFAULT_TIMEOUT_NS, &done, NULL) == GARNET_VCN5_OK && done);
        unsetenv("GARNET_VCN_ZERO_COPY");
        assert(spy.calls == 1u && surf_buf[0] == 0x7Au && surf_buf[512u * 180u] == 0xA7u);
        garnet_vcn5_session_get_stats(sess, &stats);
        assert(stats.total_cpu_copy_fallbacks == 2u);

        garnet_vcn5_session_close(sess);
        mock_grnt_assert_no_leaks(&g);
        free(surf_buf);
        mock_grnt_destroy(&g);
    }

    puts("PASS 10/10 VCN 5.0 Tier-2 256B_2D DPB + 64-row align, 4K NV12 import rounding & AV1 Tier-3/show_existing");
}

int main(void) {
    test_suite1_packet_builder_and_validator();
    test_suite2_real_mesa_codec_payloads();
    test_suite3_multi_concurrent_16_ooo_and_busy();
    test_suite4_va_reuse_and_concurrent_wait();
    test_suite5_writeback_drain_and_quarantine();
    test_suite6_killswitch_and_abi_v2_gate();
    test_suite7_automatic_fallback_zero_leaks();
    test_suite8_zero_copy_writeback_and_fallbacks();
    test_suite9_multi_idr_av1_dpb_bframes_and_resize();
    test_suite10_dpb_swizzle_4k_import_and_av1_tier3_show_existing();
    puts("ALL 10/10 DIRECT NATIVE VCN 5.0 (REAL MESA CODECS, ZERO-COPY & MULTI-IDR DPB) SUITES PASSED");
    return 0;
}
