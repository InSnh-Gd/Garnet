/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_pm4_shader_cache.h - Shared RADV/ACO GFX12 shader binary feeder
 * (ELF64 / VK_KHR_pipeline_binary / libaco), single-BO VRAM code-heap
 * suballocator, persistent SHA-256 disk cache, and GARNET_NATIVE_PM4
 * runtime kill-switch.
 */
#ifndef GARNET_METAL_PM4_GM_PM4_SHADER_CACHE_H
#define GARNET_METAL_PM4_GM_PM4_SHADER_CACHE_H

#include "gm_pm4_gfx12_defs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_PM4_SHA256_BYTES          32u
#define GM_PM4_SHA256_HEX_LEN        64u
#define GM_PM4_MAX_SHADER_BYTES      (4u * 1024u * 1024u)
#define GM_PM4_CACHE_DEFAULT_SLOTS   256u
#define GM_PM4_DISK_MAGIC            0x43344D50u /* 'PM4C' */
#define GM_PM4_DISK_VERSION          1u
#define GM_PM4_VKBIN_MAGIC           0x42504B56u /* 'VKPB' */
#define GM_PM4_VKBIN_VERSION         1u
#define GM_PM4_ELF_MACHINE_AMDGPU    224u

typedef enum {
    GM_PM4_STAGE_COMPUTE = 0,
    GM_PM4_STAGE_VS      = 1,
    GM_PM4_STAGE_PS      = 2
} gm_pm4_shader_stage_t;

/* Exact GFX1200/GFX1201 hardware shader metadata produced by ACO / RADV. */
typedef struct {
    uint32_t gc_version;       /* GM_PM4_GC_12_0_0_NAVI44 or GM_PM4_GC_12_0_1_NAVI48 */
    uint32_t stage;            /* gm_pm4_shader_stage_t */
    uint32_t rsrc1;            /* COMPUTE_PGM_RSRC1 / SPI_SHADER_PGM_RSRC1_* */
    uint32_t rsrc2;            /* COMPUTE_PGM_RSRC2 / SPI_SHADER_PGM_RSRC2_* */
    uint32_t rsrc3;            /* COMPUTE_PGM_RSRC3 / SPI_SHADER_PGM_RSRC3_* */
    uint32_t lds_blocks;       /* 512-byte (128-dword) GFX12 LDS blocks */
    uint16_t sgpr_count;       /* allocated SGPR count (<= 106) */
    uint16_t vgpr_count;       /* allocated VGPR count (<= 256) */
    uint8_t  user_sgpr_count;  /* user data SGPRs (<= 16 compute, <= 32 gfx) */
    uint8_t  wave32;           /* 1 = Wave32, 0 = Wave64 */
    uint16_t reserved0;
    uint32_t entry_offset;     /* byte offset into code payload (256-byte aligned) */
    uint32_t code_size;        /* code payload byte length (multiple of 4) */
} gm_pm4_shader_meta_t;

/* Resident shader record living inside the single VRAM code-heap BO. */
typedef struct {
    uint8_t              key[GM_PM4_SHA256_BYTES];
    gm_pm4_shader_meta_t meta;
    uint64_t             code_gpu_va;   /* 256-byte aligned base VA in code heap */
    uint64_t             entry_gpu_va;  /* code_gpu_va + meta.entry_offset */
    uint64_t             heap_offset;   /* byte offset from code-heap base */
    uint32_t             alloc_bytes;   /* total bytes reserved including guard */
    bool                 valid;
} gm_pm4_shader_entry_t;

/* Wire header for VK_KHR_pipeline_binary payload ingestion. */
typedef struct {
    uint32_t             magic;         /* GM_PM4_VKBIN_MAGIC */
    uint32_t             version;       /* GM_PM4_VKBIN_VERSION */
    gm_pm4_shader_meta_t meta;
    uint8_t              code_sha256[GM_PM4_SHA256_BYTES];
} gm_pm4_vk_binary_hdr_t;

/* Persistent disk cache file header (followed by code bytes + trailing SHA-256). */
typedef struct {
    uint32_t             magic;         /* GM_PM4_DISK_MAGIC */
    uint32_t             version;       /* GM_PM4_DISK_VERSION */
    uint8_t              key[GM_PM4_SHA256_BYTES];
    gm_pm4_shader_meta_t meta;
} gm_pm4_disk_hdr_t;

typedef struct {
    uint32_t               gc_version;
    uint64_t               heap_gpu_va;
    uint8_t               *heap_cpu_ptr;
    size_t                 heap_size_bytes;
    size_t                 heap_cursor;
    char                  *disk_dir;
    gm_pm4_shader_entry_t *entries;
    uint32_t               entry_cap;
    uint32_t               entry_count;
    uint64_t               hits;
    uint64_t               misses;
    uint64_t               disk_hits;
    uint64_t               disk_corrupt_rejects;
} gm_pm4_shader_cache_t;

/* FIPS 180-4 SHA-256 helpers. */
void gm_pm4_sha256(const void *data, size_t len, uint8_t out_digest[GM_PM4_SHA256_BYTES]);
void gm_pm4_sha256_hex(const uint8_t digest[GM_PM4_SHA256_BYTES],
                       char out_hex[GM_PM4_SHA256_HEX_LEN + 1]);

/*
 * Runtime opt-in gate for GARNET_NATIVE_PM4.
 * Pass env_override == NULL to read getenv("GARNET_NATIVE_PM4").
 * Default is disabled (false) unless explicitly set to "1", "true", "on", or "yes".
 */
bool gm_pm4_runtime_enabled(const char *env_override);

/* Validates GFX12 hardware metadata and verifies s_endpgm presence in code. */
gm_pm4_status_t gm_pm4_validate_shader_meta(const gm_pm4_shader_meta_t *meta,
                                            const uint8_t *code,
                                            size_t code_len,
                                            gm_pm4_fallback_reason_t *out_reason);

/* Lifecycle: binds a single pre-allocated VRAM code-heap BO and optional disk cache directory. */
gm_pm4_status_t gm_pm4_shader_cache_init(gm_pm4_shader_cache_t *cache,
                                         uint32_t gc_version,
                                         uint64_t heap_gpu_va,
                                         uint8_t *heap_cpu_ptr,
                                         size_t heap_size_bytes,
                                         uint32_t max_entries,
                                         const char *disk_cache_dir);
void gm_pm4_shader_cache_destroy(gm_pm4_shader_cache_t *cache);

/* Look up shader in VRAM code-heap (and optionally fall through to disk cache). */
const gm_pm4_shader_entry_t *gm_pm4_shader_cache_lookup(gm_pm4_shader_cache_t *cache,
                                                        const uint8_t key[GM_PM4_SHA256_BYTES]);

/* Insert raw ACO/ISA binary + explicit GFX12 metadata into VRAM code-heap (and disk if configured). */
gm_pm4_status_t gm_pm4_shader_cache_insert(gm_pm4_shader_cache_t *cache,
                                           const uint8_t key[GM_PM4_SHA256_BYTES],
                                           const gm_pm4_shader_meta_t *meta,
                                           const uint8_t *code,
                                           size_t code_len,
                                           const gm_pm4_shader_entry_t **out_entry);

/* Ingest an AMDGPU GFX12 ELF64 binary (.text + optional .rodata AMDHSA kernel descriptor). */
gm_pm4_status_t gm_pm4_shader_cache_ingest_elf(gm_pm4_shader_cache_t *cache,
                                               const uint8_t key[GM_PM4_SHA256_BYTES],
                                               const uint8_t *elf_bytes,
                                               size_t elf_len,
                                               const gm_pm4_shader_meta_t *meta_override,
                                               const gm_pm4_shader_entry_t **out_entry);

/* Ingest a GFX12 graphics ELF64 binary (VS or PS: .text + .AMDGPU.config or explicit metadata). */
gm_pm4_status_t gm_pm4_shader_cache_ingest_gfx_elf(gm_pm4_shader_cache_t *cache,
                                                   const uint8_t key[GM_PM4_SHA256_BYTES],
                                                   gm_pm4_shader_stage_t stage,
                                                   const uint8_t *elf_bytes,
                                                   size_t elf_len,
                                                   const gm_pm4_shader_meta_t *meta_override,
                                                   const gm_pm4_shader_entry_t **out_entry);

/* Paired VS+PS graphics shader cache lookup/ingest derived from a pipeline key. */
void gm_pm4_shader_cache_derive_stage_key(const uint8_t pipeline_key[GM_PM4_SHA256_BYTES],
                                          gm_pm4_shader_stage_t stage,
                                          uint8_t out_stage_key[GM_PM4_SHA256_BYTES]);
bool gm_pm4_shader_cache_lookup_gfx_pair(gm_pm4_shader_cache_t *cache,
                                         const uint8_t pipeline_key[GM_PM4_SHA256_BYTES],
                                         const gm_pm4_shader_entry_t **out_vs,
                                         const gm_pm4_shader_entry_t **out_ps);
gm_pm4_status_t gm_pm4_shader_cache_ingest_gfx_pair(gm_pm4_shader_cache_t *cache,
                                                    const uint8_t pipeline_key[GM_PM4_SHA256_BYTES],
                                                    const uint8_t *vs_elf,
                                                    size_t vs_elf_len,
                                                    const gm_pm4_shader_meta_t *vs_meta_override,
                                                    const uint8_t *ps_elf,
                                                    size_t ps_elf_len,
                                                    const gm_pm4_shader_meta_t *ps_meta_override,
                                                    const gm_pm4_shader_entry_t **out_vs,
                                                    const gm_pm4_shader_entry_t **out_ps);

/* Ingest a VK_KHR_pipeline_binary structured payload (gm_pm4_vk_binary_hdr_t + code). */
gm_pm4_status_t gm_pm4_shader_cache_ingest_vk_binary(gm_pm4_shader_cache_t *cache,
                                                     const uint8_t key[GM_PM4_SHA256_BYTES],
                                                     const uint8_t *vk_bin,
                                                     size_t vk_bin_len,
                                                     const gm_pm4_shader_entry_t **out_entry);

/* Explicit disk cache persistence helpers (atomic write + SHA-256 verified read). */
gm_pm4_status_t gm_pm4_shader_cache_save_disk(const gm_pm4_shader_cache_t *cache,
                                              const gm_pm4_shader_entry_t *entry);
gm_pm4_status_t gm_pm4_shader_cache_load_disk(gm_pm4_shader_cache_t *cache,
                                              const uint8_t key[GM_PM4_SHA256_BYTES],
                                              const gm_pm4_shader_entry_t **out_entry);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_PM4_GM_PM4_SHADER_CACHE_H */
