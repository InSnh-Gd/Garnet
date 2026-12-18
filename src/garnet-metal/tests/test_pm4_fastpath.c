/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_pm4_fastpath.c - Host ASan+UBSan golden regression tests for the
 * progressive-fallback native GFX1200/GFX1201 PM4 compute and WindowServer 2D
 * fast-paths, shared shader cache, ELF64/VK binary feeders, and kill-switch.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "pm4/gm_pm4_shader_cache.h"
#include "pm4/gm_pm4_compute.h"
#include "pm4/gm_pm4_ws2d.h"

static unsigned g_checks = 0u;
static unsigned g_failures = 0u;

#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        ++g_failures; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static void write_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void write_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void write_u64_le(uint8_t *p, uint64_t v) {
    write_u32_le(p, (uint32_t)(v & 0xFFFFFFFFull));
    write_u32_le(p + 4, (uint32_t)(v >> 32));
}

static uint32_t read_u32_le_buf(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Builds a minimal valid AMDGPU GFX12 ELF64 with .text, .rodata (64B KD), and .shstrtab. */
static size_t build_test_elf64(uint8_t *out, size_t cap,
                               uint32_t elf_mach,
                               uint32_t rsrc1, uint32_t rsrc2, uint32_t rsrc3,
                               uint32_t lds_bytes, bool wave32) {
    static const char shstrtab[] = "\0.text\0.rodata\0.shstrtab";
    const size_t shstr_len = sizeof(shstrtab);
    const size_t text_off = 64u;
    const size_t text_len = 16u; /* 4 instructions ending with s_endpgm */
    const size_t ro_off = text_off + text_len;
    const size_t ro_len = 64u;
    const size_t str_off = ro_off + ro_len;
    const size_t sh_off = (str_off + shstr_len + 7u) & ~7u;
    const size_t total = sh_off + 4u * 64u;
    if (cap < total) return 0u;
    memset(out, 0, total);

    /* ELF64 header */
    out[0] = 0x7Fu; out[1] = 'E'; out[2] = 'L'; out[3] = 'F';
    out[4] = 2u; /* ELFCLASS64 */
    out[5] = 1u; /* ELFDATA2LSB */
    out[6] = 1u; /* EV_CURRENT */
    write_u16_le(out + 16u, 1u); /* ET_REL */
    write_u16_le(out + 18u, GM_PM4_ELF_MACHINE_AMDGPU);
    write_u32_le(out + 20u, 1u);
    write_u64_le(out + 40u, sh_off);
    write_u32_le(out + 48u, elf_mach); /* e_flags: EF_AMDGPU_MACH (GFX1200=0x48, GFX1201=0x4E) */
    write_u16_le(out + 52u, 64u); /* e_ehsize */
    write_u16_le(out + 58u, 64u); /* e_shentsize */
    write_u16_le(out + 60u, 4u);  /* e_shnum */
    write_u16_le(out + 62u, 3u);  /* e_shstrndx = .shstrtab */

    /* .text: s_nop 0; s_nop 0; s_endpgm; s_code_end */
    write_u32_le(out + text_off + 0u,  0xBF800000u);
    write_u32_le(out + text_off + 4u,  0xBF800000u);
    write_u32_le(out + text_off + 8u,  GM_GFX12_ISA_S_ENDPGM);
    write_u32_le(out + text_off + 12u, GM_GFX12_ISA_S_CODE_END);

    /* .rodata: 64-byte AMDHSA GFX12 kernel descriptor */
    write_u32_le(out + ro_off + 0u, lds_bytes);
    write_u64_le(out + ro_off + 16u, 0ull); /* entry_offset = 0 */
    write_u32_le(out + ro_off + 44u, rsrc3);
    write_u32_le(out + ro_off + 48u, rsrc1);
    write_u32_le(out + ro_off + 52u, rsrc2);
    write_u16_le(out + ro_off + 56u, wave32 ? (1u << 10) : 0u);

    /* .shstrtab */
    memcpy(out + str_off, shstrtab, shstr_len);

    /* Section 0: SHT_NULL (already zeroed) */
    /* Section 1: .text (name @ 1) */
    uint8_t *sh1 = out + sh_off + 64u;
    write_u32_le(sh1 + 0u, 1u);
    write_u32_le(sh1 + 4u, 1u); /* SHT_PROGBITS */
    write_u64_le(sh1 + 24u, text_off);
    write_u64_le(sh1 + 32u, text_len);

    /* Section 2: .rodata (name @ 7) */
    uint8_t *sh2 = out + sh_off + 128u;
    write_u32_le(sh2 + 0u, 7u);
    write_u32_le(sh2 + 4u, 1u);
    write_u64_le(sh2 + 24u, ro_off);
    write_u64_le(sh2 + 32u, ro_len);

    /* Section 3: .shstrtab (name @ 15) */
    uint8_t *sh3 = out + sh_off + 192u;
    write_u32_le(sh3 + 0u, 15u);
    write_u32_le(sh3 + 4u, 3u); /* SHT_STRTAB */
    write_u64_le(sh3 + 24u, str_off);
    write_u64_le(sh3 + 32u, shstr_len);

    return total;
}

static bool find_packet_pair(const uint32_t *ib, uint32_t len, uint32_t w0, uint32_t w1, uint32_t *out_idx) {
    for (uint32_t i = 0u; i + 1u < len; ++i) {
        if (ib[i] == w0 && ib[i + 1u] == w1) {
            if (out_idx) *out_idx = i;
            return true;
        }
    }
    return false;
}

static void test_sha256_and_kill_switch(void) {
    /* FIPS 180-4 SHA-256 golden test vector for "abc" */
    uint8_t dig[GM_PM4_SHA256_BYTES];
    char hex[GM_PM4_SHA256_HEX_LEN + 1];
    gm_pm4_sha256("abc", 3u, dig);
    gm_pm4_sha256_hex(dig, hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

    /* Empty string golden vector */
    gm_pm4_sha256("", 0u, dig);
    gm_pm4_sha256_hex(dig, hex);
    CHECK(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);

    /* Opt-in / kill-switch override tests (default OFF unless explicitly enabled) */
    CHECK(gm_pm4_runtime_enabled("1") == true);
    CHECK(gm_pm4_runtime_enabled("true") == true);
    CHECK(gm_pm4_runtime_enabled("ON") == true);
    CHECK(gm_pm4_runtime_enabled("yes") == true);
    CHECK(gm_pm4_runtime_enabled("") == false);
    CHECK(gm_pm4_runtime_enabled("0") == false);
    CHECK(gm_pm4_runtime_enabled("false") == false);
    CHECK(gm_pm4_runtime_enabled("OFF") == false);
    CHECK(gm_pm4_runtime_enabled("no") == false);

    /* Real GARNET_NATIVE_PM4 env variable check (default OFF -> opt-in 1 -> kill-switch 0) */
    CHECK(unsetenv("GARNET_NATIVE_PM4") == 0);
    CHECK(gm_pm4_runtime_enabled(NULL) == false);
    CHECK(setenv("GARNET_NATIVE_PM4", "0", 1) == 0);
    CHECK(gm_pm4_runtime_enabled(NULL) == false);
    CHECK(setenv("GARNET_NATIVE_PM4", "1", 1) == 0);
    CHECK(gm_pm4_runtime_enabled(NULL) == true);
    /* Real GARNET_NATIVE_PM4_WS env variable check (requires BOTH GARNET_NATIVE_PM4=1 and GARNET_NATIVE_PM4_WS=1) */
    CHECK(unsetenv("GARNET_NATIVE_PM4_WS") == 0);
    CHECK(unsetenv("GARNET_NATIVE_PM4") == 0);
    gm_pm4_fallback_reason_t ws_fb = GM_PM4_FB_NONE;
    CHECK(gm_pm4_ws2d_runtime_enabled(NULL, NULL, &ws_fb) == false && ws_fb == GM_PM4_FB_KILL_SWITCH);
    CHECK(setenv("GARNET_NATIVE_PM4", "1", 1) == 0);
    CHECK(gm_pm4_ws2d_runtime_enabled(NULL, NULL, &ws_fb) == false && ws_fb == GM_PM4_FB_WS2D_OPT_IN_REQUIRED);
    CHECK(setenv("GARNET_NATIVE_PM4_WS", "1", 1) == 0);
    CHECK(gm_pm4_ws2d_runtime_enabled(NULL, NULL, &ws_fb) == true && ws_fb == GM_PM4_FB_NONE);
    CHECK(setenv("GARNET_NATIVE_PM4", "0", 1) == 0);
    CHECK(gm_pm4_ws2d_runtime_enabled(NULL, NULL, &ws_fb) == false && ws_fb == GM_PM4_FB_KILL_SWITCH);
    CHECK(unsetenv("GARNET_NATIVE_PM4_WS") == 0);
    CHECK(unsetenv("GARNET_NATIVE_PM4") == 0);
}

static void test_shader_cache_elf_vkbin_and_disk_corruption(void) {
    char tmp_dir[] = "/tmp/gm_pm4_test_XXXXXX";
    CHECK(mkdtemp(tmp_dir) != NULL);

    uint8_t code_heap[8192];
    memset(code_heap, 0, sizeof(code_heap));
    const uint64_t heap_va = 0x0000100000000000ull;

    gm_pm4_shader_cache_t cache;
    CHECK(gm_pm4_shader_cache_init(&cache, GM_PM4_GC_12_0_0_NAVI44, heap_va,
                                   code_heap, sizeof(code_heap), 16u, tmp_dir) == GM_PM4_OK);

    /* 1. ELF64 ingestion (Navi 44 / GFX1200 e_flags = 0x48) */
    uint8_t elf[1024];
    const uint32_t rsrc1 = 0x600F0001u; /* WGP_MODE | MEM_ORDERED | FLOAT_MODE=0xF0 | VGPRS=1 */
    const uint32_t rsrc2 = (4u << 1);   /* USER_SGPR = 4 */
    const uint32_t rsrc3 = 0x00000010u;
    size_t elf_len = build_test_elf64(elf, sizeof(elf), GM_PM4_EF_AMDGPU_MACH_GFX1200,
                                      rsrc1, rsrc2, rsrc3, 2048u, true);
    CHECK(elf_len > 64u);

    uint8_t key_elf[GM_PM4_SHA256_BYTES];
    gm_pm4_sha256("compute_gemm_q4", 15u, key_elf);
    const gm_pm4_shader_entry_t *e_elf = NULL;
    CHECK(gm_pm4_shader_cache_ingest_elf(&cache, key_elf, elf, elf_len, NULL, &e_elf) == GM_PM4_OK);
    CHECK(e_elf != NULL && e_elf->valid);
    CHECK((e_elf->entry_gpu_va & 255ull) == 0ull);
    CHECK(e_elf->meta.rsrc1 == rsrc1);
    CHECK(e_elf->meta.rsrc2 == rsrc2);
    CHECK(e_elf->meta.rsrc3 == rsrc3);
    CHECK(e_elf->meta.lds_blocks == 4u); /* 2048 / 512 */
    CHECK(e_elf->meta.user_sgpr_count == 4u);
    CHECK(e_elf->meta.wave32 == 1u);
    /* Verify trailing s_code_end guard was written after .text in code heap */
    CHECK(read_u32_le_buf(code_heap + e_elf->heap_offset + 16u) == GM_GFX12_ISA_S_CODE_END);

    /* Cross-architecture ELF e_flags mismatch rejections (GFX1201 ELF into GFX1200 cache & e_flags=0) */
    uint8_t elf_n48[1024];
    size_t elf_n48_len = build_test_elf64(elf_n48, sizeof(elf_n48), GM_PM4_EF_AMDGPU_MACH_GFX1201,
                                          rsrc1, rsrc2, rsrc3, 2048u, true);
    uint8_t key_mismatch[GM_PM4_SHA256_BYTES];
    gm_pm4_sha256("wrong_arch_elf", 14u, key_mismatch);
    CHECK(gm_pm4_shader_cache_ingest_elf(&cache, key_mismatch, elf_n48, elf_n48_len, NULL, NULL) == GM_PM4_ERR_CORRUPT);
    uint8_t elf_zero[1024];
    size_t elf_zero_len = build_test_elf64(elf_zero, sizeof(elf_zero), 0u,
                                           rsrc1, rsrc2, rsrc3, 2048u, true);
    CHECK(gm_pm4_shader_cache_ingest_elf(&cache, key_mismatch, elf_zero, elf_zero_len, NULL, NULL) == GM_PM4_ERR_CORRUPT);

    /* Corrupt ELF rejections */
    uint8_t bad_elf[1024];
    memcpy(bad_elf, elf, elf_len);
    bad_elf[0] = 'X';
    CHECK(gm_pm4_shader_cache_ingest_elf(&cache, key_elf, bad_elf, elf_len, NULL, NULL) == GM_PM4_ERR_CORRUPT);
    memcpy(bad_elf, elf, elf_len);
    write_u16_le(bad_elf + 18u, 62u); /* EM_X86_64 instead of EM_AMDGPU */
    CHECK(gm_pm4_shader_cache_ingest_elf(&cache, key_elf, bad_elf, elf_len, NULL, NULL) == GM_PM4_ERR_CORRUPT);
    /* Missing s_endpgm in .text */
    memcpy(bad_elf, elf, elf_len);
    write_u32_le(bad_elf + 64u + 8u, 0xBF800000u);
    CHECK(gm_pm4_shader_cache_ingest_elf(&cache, key_elf, bad_elf, elf_len, NULL, NULL) == GM_PM4_ERR_CORRUPT);

    /* 2. VK_KHR_pipeline_binary ingestion + SHA-256 verification */
    uint8_t vk_code[16];
    write_u32_le(vk_code + 0u,  0xBF800000u);
    write_u32_le(vk_code + 4u,  0xBF800000u);
    write_u32_le(vk_code + 8u,  GM_GFX12_ISA_S_ENDPGM);
    write_u32_le(vk_code + 12u, GM_GFX12_ISA_S_CODE_END);

    uint8_t vk_blob[sizeof(gm_pm4_vk_binary_hdr_t) + sizeof(vk_code)];
    gm_pm4_vk_binary_hdr_t vkh;
    memset(&vkh, 0, sizeof(vkh));
    vkh.magic = GM_PM4_VKBIN_MAGIC;
    vkh.version = GM_PM4_VKBIN_VERSION;
    vkh.meta.gc_version = GM_PM4_GC_12_0_0_NAVI44;
    vkh.meta.stage = GM_PM4_STAGE_COMPUTE;
    vkh.meta.rsrc1 = 0x600F0002u;
    vkh.meta.rsrc2 = (6u << 1);
    vkh.meta.rsrc3 = 0u;
    vkh.meta.lds_blocks = 2u;
    vkh.meta.sgpr_count = 24u;
    vkh.meta.vgpr_count = 32u;
    vkh.meta.user_sgpr_count = 6u;
    vkh.meta.wave32 = 1u;
    vkh.meta.entry_offset = 0u;
    vkh.meta.code_size = (uint32_t)sizeof(vk_code);
    gm_pm4_sha256(vk_code, sizeof(vk_code), vkh.code_sha256);
    memcpy(vk_blob, &vkh, sizeof(vkh));
    memcpy(vk_blob + sizeof(vkh), vk_code, sizeof(vk_code));

    uint8_t key_vk[GM_PM4_SHA256_BYTES];
    gm_pm4_sha256("vk_pipeline_binary_op", 21u, key_vk);
    const gm_pm4_shader_entry_t *e_vk = NULL;
    CHECK(gm_pm4_shader_cache_ingest_vk_binary(&cache, key_vk, vk_blob, sizeof(vk_blob), &e_vk) == GM_PM4_OK);
    CHECK(e_vk != NULL && e_vk->valid && e_vk->code_gpu_va == heap_va + 256ull);

    /* Bitflip in VK binary code rejected */
    vk_blob[sizeof(vkh) + 1u] ^= 0x01u;
    uint8_t key_bad_vk[GM_PM4_SHA256_BYTES];
    gm_pm4_sha256("vk_bad", 6u, key_bad_vk);
    CHECK(gm_pm4_shader_cache_ingest_vk_binary(&cache, key_bad_vk, vk_blob, sizeof(vk_blob), NULL) == GM_PM4_ERR_CORRUPT);

    gm_pm4_shader_cache_destroy(&cache);

    /* 3. Cold reload from persistent SHA-256 disk cache into fresh cache instance */
    uint8_t code_heap2[8192];
    memset(code_heap2, 0, sizeof(code_heap2));
    gm_pm4_shader_cache_t cache2;
    CHECK(gm_pm4_shader_cache_init(&cache2, GM_PM4_GC_12_0_0_NAVI44, heap_va,
                                   code_heap2, sizeof(code_heap2), 16u, tmp_dir) == GM_PM4_OK);
    const gm_pm4_shader_entry_t *reloaded = gm_pm4_shader_cache_lookup(&cache2, key_elf);
    CHECK(reloaded != NULL && reloaded->valid);
    CHECK(cache2.disk_hits == 1u);
    CHECK(reloaded->meta.rsrc1 == rsrc1 && reloaded->meta.rsrc2 == rsrc2 && reloaded->meta.rsrc3 == rsrc3);
    CHECK(reloaded->meta.lds_blocks == 4u && reloaded->meta.user_sgpr_count == 4u);

    /* Wrong GPU GC version (Navi 48 reading Navi 44 cache file) must reject */
    gm_pm4_shader_cache_t cache_n48;
    uint8_t heap_n48[4096];
    CHECK(gm_pm4_shader_cache_init(&cache_n48, GM_PM4_GC_12_0_1_NAVI48, heap_va,
                                   heap_n48, sizeof(heap_n48), 8u, tmp_dir) == GM_PM4_OK);
    CHECK(gm_pm4_shader_cache_lookup(&cache_n48, key_elf) == NULL);
    CHECK(cache_n48.disk_corrupt_rejects >= 1u);
    gm_pm4_shader_cache_destroy(&cache_n48);

    /* 4. On-disk corruption (1-bit flip) rejected cleanly */
    char hex_vk[GM_PM4_SHA256_HEX_LEN + 1];
    char vk_path[1024];
    char elf_path[1024];
    char hex_elf[GM_PM4_SHA256_HEX_LEN + 1];
    gm_pm4_sha256_hex(key_vk, hex_vk);
    gm_pm4_sha256_hex(key_elf, hex_elf);
    snprintf(vk_path, sizeof(vk_path), "%s/%s.gmpm4", tmp_dir, hex_vk);
    snprintf(elf_path, sizeof(elf_path), "%s/%s.gmpm4", tmp_dir, hex_elf);

    FILE *fp = fopen(vk_path, "r+b");
    CHECK(fp != NULL);
    if (fp) {
        CHECK(fseek(fp, (long)sizeof(gm_pm4_disk_hdr_t), SEEK_SET) == 0);
        int b = fgetc(fp);
        CHECK(b != EOF);
        CHECK(fseek(fp, (long)sizeof(gm_pm4_disk_hdr_t), SEEK_SET) == 0);
        CHECK(fputc((b ^ 0x80) & 0xFF, fp) != EOF);
        fclose(fp);
    }
    CHECK(gm_pm4_shader_cache_lookup(&cache2, key_vk) == NULL);
    CHECK(cache2.disk_corrupt_rejects >= 1u);

    /* 5. Symlink rejection on disk cache load (O_NOFOLLOW) */
    uint8_t key_sym[GM_PM4_SHA256_BYTES];
    char hex_sym[GM_PM4_SHA256_HEX_LEN + 1];
    char sym_path[1024];
    gm_pm4_sha256("symlink_attack_key", 18u, key_sym);
    gm_pm4_sha256_hex(key_sym, hex_sym);
    snprintf(sym_path, sizeof(sym_path), "%s/%s.gmpm4", tmp_dir, hex_sym);
    CHECK(symlink(elf_path, sym_path) == 0);
    CHECK(gm_pm4_shader_cache_load_disk(&cache2, key_sym, NULL) == GM_PM4_ERR_CORRUPT);

    gm_pm4_shader_cache_destroy(&cache2);
    (void)unlink(sym_path);
    (void)unlink(vk_path);
    (void)unlink(elf_path);
    (void)rmdir(tmp_dir);
}

static void test_compute_pm4_golden_and_dirty_elision(void) {
    uint8_t heap[8192];
    memset(heap, 0, sizeof(heap));
    const uint64_t heap_va = 0x0000200000000000ull;

    gm_pm4_shader_cache_t cache;
    CHECK(gm_pm4_shader_cache_init(&cache, GM_PM4_GC_12_0_1_NAVI48, heap_va,
                                   heap, sizeof(heap), 16u, NULL) == GM_PM4_OK);

    uint8_t isa[16];
    write_u32_le(isa + 0u,  0xBF800000u);
    write_u32_le(isa + 4u,  0xBF800000u);
    write_u32_le(isa + 8u,  GM_GFX12_ISA_S_ENDPGM);
    write_u32_le(isa + 12u, GM_GFX12_ISA_S_CODE_END);

    gm_pm4_shader_meta_t m1 = {
        .gc_version = GM_PM4_GC_12_0_1_NAVI48,
        .stage = GM_PM4_STAGE_COMPUTE,
        .rsrc1 = 0x600F0000u,
        .rsrc2 = (4u << 1),
        .rsrc3 = 0u,
        .lds_blocks = 0u,
        .sgpr_count = 16u,
        .vgpr_count = 16u,
        .user_sgpr_count = 4u,
        .wave32 = 1u,
        .entry_offset = 0u,
        .code_size = sizeof(isa)
    };
    uint8_t k1[GM_PM4_SHA256_BYTES], k2[GM_PM4_SHA256_BYTES];
    gm_pm4_sha256("mlx_matmul_w32", 14u, k1);
    gm_pm4_sha256("mlx_norm_w64", 12u, k2);
    const gm_pm4_shader_entry_t *sh1 = NULL, *sh2 = NULL;
    CHECK(gm_pm4_shader_cache_insert(&cache, k1, &m1, isa, sizeof(isa), &sh1) == GM_PM4_OK);

    gm_pm4_shader_meta_t m2 = m1;
    m2.rsrc1 = 0x600F0004u;
    m2.wave32 = 0u; /* Wave64 */
    CHECK(gm_pm4_shader_cache_insert(&cache, k2, &m2, isa, sizeof(isa), &sh2) == GM_PM4_OK);

    /* Eligibility matrix checks */
    gm_pm4_fallback_reason_t fb = GM_PM4_FB_NONE;
    gm_pm4_compute_eligibility_t elig = {
        .gc_version = GM_PM4_GC_12_0_1_NAVI48,
        .shader = sh1,
        .user_sgpr_count = 4u,
        .threadgroup_mem_bytes = 4096u,
        .texture_count = 0u,
        .dedicated_compute_queue = true,
        .uses_icb = false,
        .uses_non_fastpath_sampler = false,
        .env_override = "1"
    };
    CHECK(gm_pm4_compute_check_eligibility(&elig, &fb) == GM_PM4_OK && fb == GM_PM4_FB_NONE);

    /* Non-dedicated (shared RADV KGQ) queue MUST be refused */
    elig.dedicated_compute_queue = false;
    CHECK(gm_pm4_compute_check_eligibility(&elig, &fb) == GM_PM4_FALLBACK_RADV &&
          fb == GM_PM4_FB_SHARED_QUEUE_FORBIDDEN);
    elig.dedicated_compute_queue = true;

    elig.env_override = "0";
    CHECK(gm_pm4_compute_check_eligibility(&elig, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_KILL_SWITCH);
    elig.env_override = "1";

    elig.uses_icb = true;
    CHECK(gm_pm4_compute_check_eligibility(&elig, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_INDIRECT_CMD_BUFFER);
    elig.uses_icb = false;

    elig.uses_non_fastpath_sampler = true;
    CHECK(gm_pm4_compute_check_eligibility(&elig, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_UNSUPPORTED_TEXTURE_SAMPLER);
    elig.uses_non_fastpath_sampler = false;

    elig.shader = NULL;
    CHECK(gm_pm4_compute_check_eligibility(&elig, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_UNCACHED_SHADER);
    elig.shader = sh1;

    elig.user_sgpr_count = 17u;
    CHECK(gm_pm4_compute_check_eligibility(&elig, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_UNSUPPORTED_BINDING_COUNT);
    elig.user_sgpr_count = 4u;

    elig.threadgroup_mem_bytes = 65536u + 512u;
    CHECK(gm_pm4_compute_check_eligibility(&elig, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_THREADGROUP_MEM_OVERFLOW);
    elig.threadgroup_mem_bytes = 4096u;

    /* Scratch-requiring shader rejected */
    gm_pm4_shader_entry_t scratch_sh = *sh1;
    scratch_sh.meta.rsrc2 |= GM_GFX12_RSRC2_SCRATCH_EN;
    elig.shader = &scratch_sh;
    CHECK(gm_pm4_compute_check_eligibility(&elig, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_SCRATCH_REQUIRED);
    elig.shader = sh1;

    /* Golden PM4 packet emission & dirty-state elision */
    uint32_t ib[256];
    gm_pm4_compute_encoder_t enc;
    CHECK(gm_pm4_compute_encoder_init_fixed(&enc, GM_PM4_GC_12_0_1_NAVI48, ib, 256u) == GM_PM4_OK);

    CHECK(gm_pm4_compute_set_shader(&enc, sh1) == GM_PM4_OK);
    CHECK(gm_pm4_compute_set_threads(&enc, 64u, 1u, 1u) == GM_PM4_OK);
    CHECK(gm_pm4_compute_set_bda_arg(&enc, 0u, 0x0000300012340000ull) == GM_PM4_OK);
    CHECK(gm_pm4_compute_set_bda_arg(&enc, 2u, 0x0000300056780000ull) == GM_PM4_OK);
    CHECK(gm_pm4_compute_dispatch_direct(&enc, 16u, 8u, 1u, false) == GM_PM4_OK);

    uint32_t d1_len = enc.len_dw;
    /* Verify exact GFX12 SET_SH_REG COMPUTE_PGM_LO/HI packet */
    uint32_t idx = 0u;
    CHECK(find_packet_pair(ib, d1_len, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 2u), 0x20Cu, &idx));
    CHECK(ib[idx + 2u] == (uint32_t)(sh1->entry_gpu_va >> 8));
    CHECK(ib[idx + 3u] == (uint32_t)(sh1->entry_gpu_va >> 40));

    /* Verify exact COMPUTE_PGM_RSRC1/2, RSRC3, NUM_THREAD, USER_DATA_0..3, DISPATCH_DIRECT */
    CHECK(find_packet_pair(ib, d1_len, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 2u), 0x212u, &idx));
    CHECK(ib[idx + 2u] == 0x600F0000u && ib[idx + 3u] == (4u << 1));
    CHECK(find_packet_pair(ib, d1_len, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 1u), 0x228u, &idx));
    CHECK(find_packet_pair(ib, d1_len, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 3u), 0x207u, &idx));
    CHECK(ib[idx + 2u] == 64u && ib[idx + 3u] == 1u && ib[idx + 4u] == 1u);
    CHECK(find_packet_pair(ib, d1_len, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 4u), 0x240u, &idx));
    CHECK(ib[idx + 2u] == 0x12340000u && ib[idx + 3u] == 0x00003000u);
    CHECK(ib[idx + 4u] == 0x56780000u && ib[idx + 5u] == 0x00003000u);

    /* Last 5 dwords of Dispatch 1 must be DISPATCH_DIRECT (Wave32 = 0x8045) */
    CHECK(ib[d1_len - 5u] == 0xC0031502u);
    CHECK(ib[d1_len - 4u] == 16u && ib[d1_len - 3u] == 8u && ib[d1_len - 2u] == 1u);
    CHECK(ib[d1_len - 1u] == 0x8045u);

    /* Dispatch 2: same shader, same threads, same arg0, only update arg2 (s[2:3])! */
    CHECK(gm_pm4_compute_set_bda_arg(&enc, 2u, 0x00003000ABCD0000ull) == GM_PM4_OK);
    CHECK(gm_pm4_compute_dispatch_direct(&enc, 32u, 1u, 1u, true) == GM_PM4_OK);
    uint32_t d2_delta = enc.len_dw - d1_len;
    /* Only 1 changed dword (s[2], since s[3] high 32-bit 0x3000 is ALSO unchanged!) -> 3 dw SET_SH_REG + 5 dw DISPATCH_DIRECT = 8 dw! */
    CHECK(d2_delta == 8u);
    CHECK(enc.pgm_elisions == 1u);
    CHECK(enc.rsrc_elisions == 1u);
    CHECK(enc.threads_elisions == 1u);
    CHECK(enc.user_data_elisions == 3u); /* s[0], s[1], and s[3] all elided! */
    CHECK(ib[d1_len + 0u] == gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 1u));
    CHECK(ib[d1_len + 1u] == 0x242u); /* COMPUTE_USER_DATA_2 */
    CHECK(ib[d1_len + 2u] == 0xABCD0000u);
    CHECK(ib[d1_len + 3u] == 0xC0031502u);
    CHECK(ib[d1_len + 7u] == (0x8045u | GM_GFX12_DISP_PARTIAL_TG_EN));

    /* Barrier (buffer & device) + DISPATCH_INDIRECT (Wave64) + RELEASE_MEM */
    uint32_t b_off = enc.len_dw;
    CHECK(gm_pm4_compute_emit_barrier(&enc, GM_PM4_BARRIER_DEVICE) == GM_PM4_OK);
    CHECK(enc.len_dw - b_off == 10u);
    CHECK(ib[b_off + 0u] == 0xC0004600u && ib[b_off + 1u] == 0x407u);
    CHECK(ib[b_off + 2u] == 0xC0065800u && ib[b_off + 9u] == 0x1C3F1u);

    /* Switch to Wave64 shader + indirect dispatch */
    CHECK(gm_pm4_compute_set_shader(&enc, sh2) == GM_PM4_OK);
    CHECK(gm_pm4_compute_dispatch_indirect(&enc, 0x0000300099990001ull, false) == GM_PM4_ERR_INVALID_ARG); /* unaligned */
    CHECK(gm_pm4_compute_dispatch_indirect(&enc, 0x0000300099990020ull, false) == GM_PM4_OK);
    CHECK(ib[enc.len_dw - 4u] == 0xC0021602u);
    CHECK(ib[enc.len_dw - 3u] == 0x99990020u);
    CHECK(ib[enc.len_dw - 2u] == 0x00003000u);
    CHECK(ib[enc.len_dw - 1u] == 0x0045u); /* Wave64 initiator */

    /* Explicit compute state reset BEFORE trailing RELEASE_MEM fence */
    uint32_t rst_off = enc.len_dw;
    CHECK(gm_pm4_compute_emit_state_reset(&enc) == GM_PM4_OK);
    CHECK(enc.hw_state_valid == false);
    CHECK(find_packet_pair(ib + rst_off, enc.len_dw - rst_off,
                           gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u),
                           GM_GFX12_EVENT_WORD_CS_PARTIAL_FLUSH, NULL));
    CHECK(find_packet_pair(ib + rst_off, enc.len_dw - rst_off,
                           gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 3u),
                           gm_gfx12_sh_reg_off(GM_R_00B810_COMPUTE_START_X), NULL));

    /* 64-bit timeline fence RELEASE_MEM with interrupt enabled (final packet before NOP pad) */
    uint32_t rm_off = enc.len_dw;
    CHECK(gm_pm4_compute_emit_release_mem(&enc, 0x0000300000000004ull, 99ull, true, false) == GM_PM4_ERR_INVALID_ARG); /* not 8B aligned */
    CHECK(gm_pm4_compute_emit_release_mem(&enc, 0x0000300000001000ull, 0x1122334455667788ull, true, false) == GM_PM4_OK);
    CHECK(ib[rm_off + 0u] == 0xC0064900u);
    CHECK(ib[rm_off + 1u] == 0x06600514u); /* Exact parity with amdgpu::pm4_release_mem_dw1() */
    CHECK(ib[rm_off + 2u] == ((2u << 29) | (2u << 24))); /* DATA_SEL=64bit | INT_SEL=SEND_INT */
    CHECK(ib[rm_off + 3u] == 0x00001000u && ib[rm_off + 4u] == 0x00003000u);
    CHECK(ib[rm_off + 5u] == 0x55667788u && ib[rm_off + 6u] == 0x11223344u);

    uint32_t pre_finalize = enc.len_dw;
    CHECK(gm_pm4_compute_encoder_finalize(&enc) == GM_PM4_OK);
    CHECK((enc.len_dw & 7u) == 0u);
    /* Since state reset was already emitted before fence, finalize only adds NOP alignment pad */
    CHECK(enc.len_dw - pre_finalize < 8u);

    /* RDNA4N_SEL_SUBMIT framing check */
    gm_pm4_compute_submit_frame_t frame;
    CHECK(gm_pm4_compute_frame_submit(&enc, 7u, 0x0000300000010000ull,
                                      true, 42u, 16u, &frame) == GM_PM4_OK);
    CHECK(frame.hdr.abi == RDNA4N_ABI_VERSION);
    CHECK(frame.hdr.ctx_id == 7u && frame.hdr.num_ibs == 1u);
    CHECK(frame.hdr.flags == RDNA4N_CS_HAS_FENCE);
    CHECK(frame.hdr.fence_handle == 42u && frame.hdr.fence_offset == 16u);
    CHECK(frame.ib.ip_type == RDNA4N_HW_IP_COMPUTE);
    CHECK((frame.ib.flags & RDNA4N_IB_FLAG_EMIT_MEM_SYNC) != 0u);
    CHECK(frame.ib.ib_bytes == enc.len_dw * 4u);
    CHECK(frame.ib.va_start == 0x0000300000010000ull);

    /* Fixed IB overflow must reject atomically without partial writes */
    uint32_t tiny_ib[16];
    gm_pm4_compute_encoder_t tiny;
    CHECK(gm_pm4_compute_encoder_init_fixed(&tiny, GM_PM4_GC_12_0_1_NAVI48, tiny_ib, 16u) == GM_PM4_OK);
    CHECK(gm_pm4_compute_set_shader(&tiny, sh1) == GM_PM4_OK);
    CHECK(gm_pm4_compute_dispatch_direct(&tiny, 1u, 1u, 1u, false) == GM_PM4_ERR_IB_OVERFLOW);
    CHECK(tiny.len_dw == 0u && tiny.overflowed == true);

    /* Growable IB expands cleanly and enforces max_dw ceiling */
    gm_pm4_compute_encoder_t grow;
    CHECK(gm_pm4_compute_encoder_init_growable(&grow, GM_PM4_GC_12_0_1_NAVI48, 8u, 128u) == GM_PM4_OK);
    CHECK(gm_pm4_compute_set_shader(&grow, sh1) == GM_PM4_OK);
    CHECK(gm_pm4_compute_dispatch_direct(&grow, 4u, 1u, 1u, false) == GM_PM4_OK);
    CHECK(grow.cap_dw >= grow.len_dw && grow.cap_dw <= 128u);
    /* Repeated barriers until hitting 128 dw ceiling */
    gm_pm4_status_t last_st = GM_PM4_OK;
    for (int i = 0; i < 20; ++i) {
        last_st = gm_pm4_compute_emit_barrier(&grow, GM_PM4_BARRIER_BUFFER);
        if (last_st == GM_PM4_ERR_IB_OVERFLOW) break;
    }
    CHECK(last_st == GM_PM4_ERR_IB_OVERFLOW);
    CHECK(grow.len_dw <= 128u);
    gm_pm4_compute_encoder_destroy(&grow);

    gm_pm4_shader_cache_destroy(&cache);
}

static void test_ws2d_eligibility_fallback_and_golden_ib(void) {
    CHECK(gm_pm4_gc_is_gfx12(GM_PM4_GC_12_0_0_NAVI44) == true);
    CHECK(gm_pm4_gc_is_gfx12(GM_PM4_GC_12_0_1_NAVI48) == true);
    CHECK(gm_pm4_gc_is_gfx12(0x0B0000u) == false);

    uint8_t heap[8192];
    memset(heap, 0, sizeof(heap));
    gm_pm4_shader_cache_t cache;
    CHECK(gm_pm4_shader_cache_init(&cache, GM_PM4_GC_12_0_0_NAVI44, 0x0000400000000000ull,
                                   heap, sizeof(heap), 16u, NULL) == GM_PM4_OK);

    uint8_t isa[16];
    write_u32_le(isa + 0u,  0xBF800000u);
    write_u32_le(isa + 4u,  0xBF800000u);
    write_u32_le(isa + 8u,  GM_GFX12_ISA_S_ENDPGM);
    write_u32_le(isa + 12u, GM_GFX12_ISA_S_CODE_END);

    gm_pm4_shader_meta_t m_vs = {
        .gc_version = GM_PM4_GC_12_0_0_NAVI44, .stage = GM_PM4_STAGE_VS,
        .rsrc1 = 0x000F0001u, .rsrc2 = (2u << 1), .sgpr_count = 16u, .vgpr_count = 16u,
        .user_sgpr_count = 2u, .wave32 = 1u, .code_size = sizeof(isa)
    };
    gm_pm4_shader_meta_t m_ps = m_vs;
    m_ps.stage = GM_PM4_STAGE_PS;
    m_ps.user_sgpr_count = 4u;
    gm_pm4_shader_meta_t m_cs = m_vs;
    m_cs.stage = GM_PM4_STAGE_COMPUTE;
    m_cs.rsrc1 = 0x600F0001u;
    m_cs.user_sgpr_count = 6u;

    uint8_t kvs[32], kps[32], kcs[32];
    gm_pm4_sha256("ws2d_vs", 7u, kvs);
    gm_pm4_sha256("ws2d_ps", 7u, kps);
    gm_pm4_sha256("ws2d_cs", 7u, kcs);
    const gm_pm4_shader_entry_t *sh_vs = NULL, *sh_ps = NULL, *sh_cs = NULL;
    CHECK(gm_pm4_shader_cache_insert(&cache, kvs, &m_vs, isa, sizeof(isa), &sh_vs) == GM_PM4_OK);
    CHECK(gm_pm4_shader_cache_insert(&cache, kps, &m_ps, isa, sizeof(isa), &sh_ps) == GM_PM4_OK);
    CHECK(gm_pm4_shader_cache_insert(&cache, kcs, &m_cs, isa, sizeof(isa), &sh_cs) == GM_PM4_OK);

    /* Admitted 3-layer desktop composite pass */
    gm_pm4_ws2d_layer_t layers[3];
    memset(layers, 0, sizeof(layers));
    layers[0].op = GM_PM4_WS2D_OP_SOLID_FILL;
    layers[0].blend = GM_PM4_WS2D_BLEND_OPAQUE;
    layers[0].filter = GM_PM4_WS2D_FILTER_NONE;
    layers[0].layer_desc_va = 0x0000500000010000ull;
    layers[0].clip_rect = (gm_pm4_ws2d_rect_t){ 0u, 0u, 3840u, 2160u };
    layers[0].transform = gm_pm4_ws2d_identity_matrix();
    layers[0].opacity = 1.0f;

    layers[1].op = GM_PM4_WS2D_OP_LAYER_BLIT;
    layers[1].blend = GM_PM4_WS2D_BLEND_PREMUL_SRC_OVER;
    layers[1].filter = GM_PM4_WS2D_FILTER_NONE;
    layers[1].src_mtl_format = GM_MTL_FMT_BGRA8_SRGB;
    layers[1].src_gpu_va = 0x0000500001000000ull;
    layers[1].src_width = 1920u;
    layers[1].src_height = 1080u;
    layers[1].layer_desc_va = 0x0000500000010100ull;
    layers[1].clip_rect = (gm_pm4_ws2d_rect_t){ 100u, 100u, 2020u, 1180u };
    layers[1].transform = gm_pm4_ws2d_identity_matrix();
    layers[1].opacity = 1.0f;

    layers[2].op = GM_PM4_WS2D_OP_ROUNDED_RECT;
    layers[2].blend = GM_PM4_WS2D_BLEND_PREMUL_SRC_OVER; /* Same blend + scissor as layer 1 -> elided! */
    layers[2].filter = GM_PM4_WS2D_FILTER_NONE;
    layers[2].src_mtl_format = GM_MTL_FMT_RGBA16_FLOAT;
    layers[2].src_gpu_va = 0x0000500002000000ull;
    layers[2].layer_desc_va = 0x0000500000010200ull;
    layers[2].clip_rect = (gm_pm4_ws2d_rect_t){ 100u, 100u, 2020u, 1180u };
    layers[2].transform = gm_pm4_ws2d_identity_matrix();
    layers[2].corner_radius = 12.0f;
    layers[2].opacity = 0.9f;

    gm_pm4_ws2d_pass_desc_t pass = {
        .gc_version = GM_PM4_GC_12_0_0_NAVI44,
        .mode = GM_PM4_WS2D_MODE_GFX_KGQ,
        .dst_mtl_format = GM_MTL_FMT_BGRA8_UNORM,
        .dst_bo_handle = 11u,
        .dst_gpu_va = 0x0000500010000000ull,
        .dst_bo_offset = 0ull,
        .dst_width = 3840u,
        .dst_height = 2160u,
        .dst_pitch_bytes = 3840u * 4u, /* 15360 is 256-byte aligned */
        .dst_swizzle_mode = 0u,
        .color_target_count = 1u,
        .sample_count = 1u,
        .has_depth_stencil = false,
        .layers = layers,
        .layer_count = 3u,
        .vs_shader = sh_vs,
        .ps_shader = sh_ps,
        .compute_shader = sh_cs,
        .env_override = "1",
        .ws_env_override = NULL
    };

    /* Default OFF: unset GARNET_NATIVE_PM4_WS MUST fall back to RADV */
    gm_pm4_fallback_reason_t fb = GM_PM4_FB_NONE;
    CHECK(unsetenv("GARNET_NATIVE_PM4_WS") == 0);
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV &&
          fb == GM_PM4_FB_WS2D_OPT_IN_REQUIRED);
    pass.ws_env_override = "0";
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV &&
          fb == GM_PM4_FB_WS2D_OPT_IN_REQUIRED);
    /* Opt-in via GARNET_NATIVE_PM4_WS=1 enables WS2D when master switch is ON */
    pass.ws_env_override = "1";

    /* Verify all 7 supported target formats are admitted */
    const uint32_t ok_fmts[7] = {
        GM_MTL_FMT_RGBA8_UNORM, GM_MTL_FMT_RGBA8_SRGB,
        GM_MTL_FMT_BGRA8_UNORM, GM_MTL_FMT_BGRA8_SRGB,
        GM_MTL_FMT_RGB10A2_UNORM, GM_MTL_FMT_BGR10A2_UNORM,
        GM_MTL_FMT_RGBA16_FLOAT
    };
    for (int f = 0; f < 7; ++f) {
        pass.dst_mtl_format = ok_fmts[f];
        CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_OK && fb == GM_PM4_FB_NONE);
    }
    pass.dst_mtl_format = GM_MTL_FMT_BGRA8_UNORM;

    /* Per-pass fallback rejection matrix */
    pass.env_override = "0";
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_KILL_SWITCH);
    pass.env_override = "1";

    layers[1].filter = GM_PM4_WS2D_FILTER_GAUSSIAN_BLUR;
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_WS2D_COMPLEX_FILTER);
    layers[1].filter = GM_PM4_WS2D_FILTER_COREIMAGE;
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_WS2D_COMPLEX_FILTER);
    layers[1].filter = GM_PM4_WS2D_FILTER_NONE;

    layers[1].has_3d_perspective = true;
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_WS2D_3D_PERSPECTIVE);
    layers[1].has_3d_perspective = false;
    layers[1].transform.px = 0.002f;
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_WS2D_3D_PERSPECTIVE);
    layers[1].transform.px = 0.0f;

    layers[1].blend = GM_PM4_WS2D_BLEND_MULTIPLY;
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_WS2D_UNSUPPORTED_BLEND);
    layers[1].blend = GM_PM4_WS2D_BLEND_PREMUL_SRC_OVER;

    pass.dst_mtl_format = 152u; /* BC7 unsupported for WS2D */
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_WS2D_UNSUPPORTED_FORMAT);
    pass.dst_mtl_format = GM_MTL_FMT_BGRA8_UNORM;

    pass.has_depth_stencil = true;
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_WS2D_DEPTH_STENCIL);
    pass.has_depth_stencil = false;

    pass.sample_count = 4u;
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_WS2D_MSAA_OR_MRT);
    pass.sample_count = 1u;

    pass.color_target_count = 2u;
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_WS2D_MSAA_OR_MRT);
    pass.color_target_count = 1u;

    pass.ps_shader = NULL;
    CHECK(gm_pm4_ws2d_can_handle(&pass, &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_UNCACHED_SHADER);
    pass.ps_shader = sh_ps;

    /* Golden GFX KGQ 2D IB build & register verification */
    uint32_t ib[512];
    gm_pm4_ws2d_build_result_t built;
    CHECK(gm_pm4_ws2d_build_pass(&pass, ib, 512u, true, 0x0000500000002000ull, 77ull, true,
                                 &fb, &built) == GM_PM4_OK);
    CHECK(fb == GM_PM4_FB_NONE);
    CHECK(built.hw_ip_type == RDNA4N_HW_IP_GFX);
    CHECK(built.draws_emitted == 3u);
    CHECK(built.blend_elisions == 1u);
    CHECK(built.scissor_elisions == 1u);
    CHECK(built.emitted_clear_state == true);
    CHECK(built.emitted_hiz_l2_tlb_flush == true);
    CHECK(built.needs_radv_full_state_reemit == true);
    CHECK((built.len_dw & 7u) == 0u);
    CHECK(built.present.use_sdma_direct_copy == false);

    /* Verify key GFX1200/GFX1201 NGG-VS+PS / SC / CB / DB packets + Context Desync Guard in KGQ IB */
    uint32_t idx = 0u;
    CHECK(ib[0] == gm_pm4_pkt3(GM_PM4_OP_CONTEXT_CONTROL, 1u) && ib[1] == 0x80000000u);
    CHECK(ib[3] == gm_pm4_pkt3(GM_PM4_OP_CLEAR_STATE, 0u) && ib[4] == 0u); /* Prologue CLEAR_STATE */
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_CONTEXT_REG, 2u),
                           gm_gfx12_ctx_reg_off(GM_R_02806C_DB_SHADER_CONTROL), &idx));
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_CONTEXT_REG, 2u),
                           gm_gfx12_ctx_reg_off(GM_R_028180_PA_SC_SCREEN_SCISSOR_TL), &idx));
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_CONTEXT_REG, 5u),
                           gm_gfx12_ctx_reg_off(GM_R_028204_PA_SC_WINDOW_SCISSOR_TL), &idx));
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_CONTEXT_REG, 5u),
                           gm_gfx12_ctx_reg_off(GM_R_028650_SPI_SHADER_Z_FORMAT), &idx));
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_CONTEXT_REG, 1u),
                           gm_gfx12_ctx_reg_off(GM_R_028814_PA_CL_VTE_CNTL), &idx));
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_CONTEXT_REG, 2u),
                           gm_gfx12_ctx_reg_off(GM_R_028A48_PA_SC_MODE_CNTL_0), &idx));
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_CONTEXT_REG, 1u),
                           gm_gfx12_ctx_reg_off(GM_R_028A98_VGT_SHADER_STAGES_EN), &idx));
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_CONTEXT_REG, 5u),
                           gm_gfx12_ctx_reg_off(GM_R_028C60_CB_COLOR0_BASE), &idx));
    CHECK(ib[idx + 2u] == (uint32_t)(pass.dst_gpu_va >> 8));
    CHECK(ib[idx + 6u] == GM_CB_FDCC_FRAGMENT_COMPRESS_DISABLE);
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_CONTEXT_REG, 1u),
                           gm_gfx12_ctx_reg_off(GM_R_028EC0_CB_COLOR0_INFO), &idx));
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_UCONFIG_REG, 1u),
                           gm_gfx12_ucfg_reg_off(GM_R_030908_VGT_PRIMITIVE_TYPE), &idx));
    CHECK(ib[idx + 2u] == GM_VGT_PT_TRISTRIP);
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_UCONFIG_REG, 1u),
                           gm_gfx12_ucfg_reg_off(GM_R_03096C_GE_CNTL), &idx));
    /* Verify SPI_SHADER_PGM_LO/HI_GS (2 dw @ 0xB210) is split from RSRC1/2_GS (2 dw @ 0xB228)! */
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_SH_REG, 2u),
                           gm_gfx12_sh_reg_off(GM_R_00B210_SPI_SHADER_PGM_LO_GS), &idx));
    CHECK(!find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_SH_REG, 4u),
                            gm_gfx12_sh_reg_off(GM_R_00B210_SPI_SHADER_PGM_LO_GS), NULL));
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_SET_SH_REG, 2u),
                           gm_gfx12_sh_reg_off(GM_R_00B228_SPI_SHADER_PGM_RSRC1_GS), &idx));
    CHECK(ib[idx + 2u] == sh_vs->meta.rsrc1 && ib[idx + 3u] == sh_vs->meta.rsrc2);
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u),
                           GM_GFX12_EVENT_WORD_PS_PARTIAL_FLUSH, &idx));
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u),
                           GM_GFX12_EVENT_WORD_DB_CACHE_FLUSH_AND_INV, &idx));
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u),
                           GM_GFX12_EVENT_WORD_CACHE_FLUSH_AND_INV, &idx));
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_PFP_SYNC_ME, 0u), 0u, &idx));
    /* Epilogue CLEAR_STATE must follow PFP_SYNC_ME */
    CHECK(ib[idx + 2u] == gm_pm4_pkt3(GM_PM4_OP_CLEAR_STATE, 0u) && ib[idx + 3u] == 0u);
    CHECK(find_packet_pair(ib, built.len_dw, gm_pm4_pkt3(GM_PM4_OP_RELEASE_MEM, 6u),
                           gm_pm4_release_mem_dw1(GM_GFX12_EVENT_CACHE_FLUSH_AND_INV_TS, true), &idx));

    /* Frame RDNA4N_SEL_SUBMIT for KGQ */
    gm_pm4_ws2d_submit_frame_t sframe;
    CHECK(gm_pm4_ws2d_frame_submit(&built, 3u, 0x0000500000020000ull, false, 0u, 0u, &sframe) == GM_PM4_OK);
    CHECK(sframe.ib.ip_type == RDNA4N_HW_IP_GFX && sframe.ib.ib_bytes == built.len_dw * 4u);
    CHECK((sframe.ib.flags & RDNA4N_IB_FLAG_EMIT_MEM_SYNC) != 0u);

    /* Compute-2D mode + SDMA direct copy check */
    gm_pm4_ws2d_layer_t full_blit = layers[1];
    full_blit.blend = GM_PM4_WS2D_BLEND_OPAQUE;
    full_blit.src_mtl_format = GM_MTL_FMT_RGB10A2_UNORM;
    full_blit.src_width = 3840u;
    full_blit.src_height = 2160u;
    full_blit.clip_rect = (gm_pm4_ws2d_rect_t){ 0u, 0u, 3840u, 2160u };

    pass.mode = GM_PM4_WS2D_MODE_COMPUTE_2D;
    pass.dst_mtl_format = GM_MTL_FMT_RGB10A2_UNORM;
    pass.layers = &full_blit;
    pass.layer_count = 1u;

    CHECK(gm_pm4_ws2d_build_pass(&pass, ib, 512u, true, 0x0000500000002000ull, 88ull, false,
                                 &fb, &built) == GM_PM4_OK);
    CHECK(built.hw_ip_type == RDNA4N_HW_IP_COMPUTE);
    CHECK(built.draws_emitted == 1u);
    CHECK(built.present.use_sdma_direct_copy == true);
    CHECK(built.present.need_sdma_gcr_rinse == true);
    CHECK(built.present.sdma_gcr_cntl == 0xC3A1u);
    CHECK(built.needs_radv_full_state_reemit == false);

    /* BGR10A2Unorm (94) full-blit compute-2D pass */
    full_blit.src_mtl_format = GM_MTL_FMT_BGR10A2_UNORM;
    pass.dst_mtl_format = GM_MTL_FMT_BGR10A2_UNORM;
    CHECK(gm_pm4_ws2d_build_pass(&pass, ib, 512u, true, 0x0000500000002000ull, 89ull, false,
                                 &fb, &built) == GM_PM4_OK);
    CHECK(built.present.use_sdma_direct_copy == true);

    /* KGQ IB overflow check */
    pass.mode = GM_PM4_WS2D_MODE_GFX_KGQ;
    uint32_t small_ws_ib[16];
    gm_pm4_ws2d_build_result_t small_res;
    CHECK(gm_pm4_ws2d_build_pass(&pass, small_ws_ib, 16u, false, 0ull, 0ull, false,
                                 &fb, &small_res) == GM_PM4_ERR_IB_OVERFLOW);
    CHECK(small_res.len_dw == 0u);

    gm_pm4_shader_cache_destroy(&cache);
}

static radv_darwin_compute_pm4_v1 make_test_aco_pm4(uint32_t gc_ver, uint32_t num_user_sgprs, uint32_t wave_size) {
    radv_darwin_compute_pm4_v1 p;
    memset(&p, 0, sizeof(p));
    p.abi_version = RADV_DARWIN_COMPUTE_PM4_ABI_V1;
    p.struct_size = (uint32_t)sizeof(p);
    p.code_va = 0x0000100020001000ull;
    p.code_size = 512u;
    p.exec_size = 448u;
    p.rsrc1 = 0xE00C0004u;
    p.rsrc2 = ((num_user_sgprs & 0x1Fu) << 1) | GM_GFX12_RSRC2_TGID_X_EN;
    p.rsrc3 = 0x00000012u;
    p.compute_resource_limits = 0x01000033u;
    p.compute_num_thread[0] = 64u;
    p.compute_num_thread[1] = 2u;
    p.compute_num_thread[2] = 1u;
    p.cs_local_size[0] = 64u;
    p.cs_local_size[1] = 2u;
    p.cs_local_size[2] = 1u;
    p.wave_size = wave_size;
    p.lds_size_bytes = 2048u;
    p.scratch_bytes_per_wave = 0u;
    p.address32_hi = 0x00000001u;
    p.num_user_sgprs = num_user_sgprs;
    p.push_constant_size = 32u;
    p.gc_version = gc_ver;
    p.flags = (wave_size == 32u) ? RADV_DARWIN_CS_PM4_F_WAVE32 : 0u;
    for (uint32_t i = 0u; i < RADV_DARWIN_COMPUTE_MAX_SETS; ++i) {
        p.user_sgpr_locs.descriptor_sets[i].sgpr_idx = -1;
    }
    p.user_sgpr_locs.indirect_descriptors.sgpr_idx = -1;
    p.user_sgpr_locs.push_constants.sgpr_idx = -1;
    p.user_sgpr_locs.inline_push_constants.sgpr_idx = -1;
    p.user_sgpr_locs.dynamic_descriptors.sgpr_idx = -1;
    p.user_sgpr_locs.dynamic_descriptors_offset_addr.sgpr_idx = -1;
    p.user_sgpr_locs.cs_grid_size.sgpr_idx = -1;
    p.user_sgpr_locs.cs_state.sgpr_idx = -1;
    p.user_sgpr_locs.cs_sbt_descriptors.sgpr_idx = -1;
    return p;
}

static void test_aco_compute_pm4_abi_and_user_sgpr_encoding(void) {
    /* 1. Exact Mesa 27 ABI layout assertions (standalone mirror of radv_darwin_pm4.h). */
    CHECK(sizeof(radv_darwin_user_sgpr_loc_v1) == 2u);
    CHECK(sizeof(radv_darwin_compute_user_sgpr_locs_v1) == 88u);
    CHECK(sizeof(radv_darwin_compute_pm4_v1) == 240u);
    CHECK(offsetof(radv_darwin_compute_pm4_v1, user_sgpr_locs) == 120u);
    CHECK(sizeof(radv_darwin_timeline_dep_v1) == 16u);
#if UINTPTR_MAX == 0xFFFFFFFFFFFFFFFFull
    CHECK(sizeof(radv_darwin_pm4_submit_v1) == 96u);
#endif

    /* 2. Direct descriptor sets + sparse inline push constants + push_constants VA +
     *    3-SGPR inline cs_grid_size + cs_state (KCQ=1) on Navi 44. */
    radv_darwin_compute_pm4_v1 pm4 = make_test_aco_pm4(GM_PM4_GC_12_0_0_NAVI44, 10u, 32u);
    pm4.flags |= RADV_DARWIN_CS_PM4_F_LOADS_PUSH_CONSTANTS |
                 RADV_DARWIN_CS_PM4_F_USES_GRID_SIZE |
                 RADV_DARWIN_CS_PM4_F_GRID_SIZE_IN_USER_SGPR |
                 RADV_DARWIN_CS_PM4_F_USES_CS_STATE;
    pm4.user_sgpr_locs.descriptor_sets_enabled = (1u << 0) | (1u << 2);
    pm4.user_sgpr_locs.descriptor_sets[0] = (radv_darwin_user_sgpr_loc_v1){ 0, 1u };
    pm4.user_sgpr_locs.descriptor_sets[2] = (radv_darwin_user_sgpr_loc_v1){ 1, 1u };
    pm4.user_sgpr_locs.push_constants = (radv_darwin_user_sgpr_loc_v1){ 2, 1u };
    pm4.inline_push_constant_mask = (1ull << 0) | (1ull << 2) | (1ull << 5);
    pm4.user_sgpr_locs.inline_push_constants = (radv_darwin_user_sgpr_loc_v1){ 3, 3u };
    pm4.user_sgpr_locs.cs_grid_size = (radv_darwin_user_sgpr_loc_v1){ 6, 3u };
    pm4.user_sgpr_locs.cs_state = (radv_darwin_user_sgpr_loc_v1){ 9, 1u };

    gm_pm4_fallback_reason_t fb = GM_PM4_FB_NONE;
    CHECK(gm_pm4_compute_check_aco_eligibility(&pm4, GM_PM4_GC_12_0_0_NAVI44, 4096u, true, "1", &fb) == GM_PM4_OK);
    CHECK(gm_pm4_compute_check_aco_eligibility(&pm4, GM_PM4_GC_12_0_0_NAVI44, 4096u, true, "0", &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_KILL_SWITCH);
    CHECK(gm_pm4_compute_check_aco_eligibility(&pm4, GM_PM4_GC_12_0_0_NAVI44, 4096u, false, "1", &fb) == GM_PM4_FALLBACK_RADV && fb == GM_PM4_FB_SHARED_QUEUE_FORBIDDEN);

    uint32_t pc_words[8] = { 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u,
                             0x55555555u, 0x66666666u, 0x77777777u, 0x88888888u };
    gm_pm4_aco_bindings_t binds;
    memset(&binds, 0, sizeof(binds));
    binds.set_vas[0] = 0x0000000112340000ull;
    binds.set_vas[2] = 0x00000001ABCD0040ull;
    binds.set_valid_mask = (1u << 0) | (1u << 2);
    binds.push_const_va = 0x0000000100080100ull;
    binds.push_data = (const uint8_t *)pc_words;
    binds.push_data_size = sizeof(pc_words);
    binds.grid_size[0] = 16u; binds.grid_size[1] = 8u; binds.grid_size[2] = 2u;
    binds.is_compute_queue = true;

    uint32_t ib[256];
    gm_pm4_compute_encoder_t enc;
    CHECK(gm_pm4_compute_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44, ib, 256u) == GM_PM4_OK);
    CHECK(gm_pm4_compute_set_aco_shader(&enc, &pm4) == GM_PM4_OK);
    CHECK(gm_pm4_compute_encode_aco_user_sgprs(&enc, &pm4, &binds, &fb) == GM_PM4_OK);
    CHECK(gm_pm4_compute_dispatch_direct(&enc, 16u, 8u, 2u, false) == GM_PM4_OK);
    CHECK(gm_pm4_compute_encoder_finalize(&enc) == GM_PM4_OK);

    /* Verify exact GFX12 register & user-SGPR payload in emitted PM4 stream. */
    uint32_t idx = 0u;
    CHECK(find_packet_pair(ib, enc.len_dw, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 2u),
                           gm_gfx12_sh_reg_off(GM_R_00B830_COMPUTE_PGM_LO), &idx));
    CHECK(ib[idx + 2u] == (uint32_t)(pm4.code_va >> 8) && ib[idx + 3u] == (uint32_t)(pm4.code_va >> 40));

    CHECK(find_packet_pair(ib, enc.len_dw, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 2u),
                           gm_gfx12_sh_reg_off(GM_R_00B848_COMPUTE_PGM_RSRC1), &idx));
    CHECK(ib[idx + 2u] == pm4.rsrc1 && ib[idx + 3u] == pm4.rsrc2);

    CHECK(find_packet_pair(ib, enc.len_dw, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 1u),
                           gm_gfx12_sh_reg_off(GM_R_00B8A0_COMPUTE_PGM_RSRC3), &idx));
    CHECK(ib[idx + 2u] == pm4.rsrc3);

    CHECK(find_packet_pair(ib, enc.len_dw, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 3u),
                           gm_gfx12_sh_reg_off(GM_R_00B854_COMPUTE_RESOURCE_LIMITS), &idx));
    CHECK(ib[idx + 2u] == pm4.compute_resource_limits);

    CHECK(find_packet_pair(ib, enc.len_dw, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 3u),
                           gm_gfx12_sh_reg_off(GM_R_00B81C_COMPUTE_NUM_THREAD_X), &idx));
    CHECK(ib[idx + 2u] == 64u && ib[idx + 3u] == 2u && ib[idx + 4u] == 1u);

    CHECK(find_packet_pair(ib, enc.len_dw, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 10u),
                           gm_gfx12_sh_reg_off(GM_R_00B900_COMPUTE_USER_DATA_0), &idx));
    CHECK(ib[idx + 2u] == 0x12340000u);  /* set 0 low32 */
    CHECK(ib[idx + 3u] == 0xABCD0040u);  /* set 2 low32 */
    CHECK(ib[idx + 4u] == 0x00080100u);  /* push_constants low32 */
    CHECK(ib[idx + 5u] == 0x11111111u);  /* inline bit 0 */
    CHECK(ib[idx + 6u] == 0x33333333u);  /* inline bit 2 */
    CHECK(ib[idx + 7u] == 0x66666666u);  /* inline bit 5 */
    CHECK(ib[idx + 8u] == 16u && ib[idx + 9u] == 8u && ib[idx + 10u] == 2u); /* cs_grid_size */
    CHECK(ib[idx + 11u] == 1u);          /* cs_state KCQ */

    /* 3. Fail-closed guards: address32_hi mismatch, indirect w/ inline grid_size, scratch, dynamic offsets. */
    gm_pm4_aco_bindings_t bad_hi = binds;
    bad_hi.set_vas[0] = 0x0000000212340000ull; /* hi=2 != address32_hi=1 */
    CHECK(gm_pm4_compute_encode_aco_user_sgprs(&enc, &pm4, &bad_hi, &fb) == GM_PM4_FALLBACK_RADV);
    CHECK(fb == GM_PM4_FB_VA_OUTSIDE_ADDR32_HI);

    gm_pm4_aco_bindings_t bad_pc_hi = binds;
    bad_pc_hi.push_const_va = 0x0000000900080100ull;
    CHECK(gm_pm4_compute_encode_aco_user_sgprs(&enc, &pm4, &bad_pc_hi, &fb) == GM_PM4_FALLBACK_RADV);
    CHECK(fb == GM_PM4_FB_VA_OUTSIDE_ADDR32_HI);

    gm_pm4_aco_bindings_t bad_ind_grid = binds;
    bad_ind_grid.is_indirect_dispatch = true;
    CHECK(gm_pm4_compute_encode_aco_user_sgprs(&enc, &pm4, &bad_ind_grid, &fb) == GM_PM4_FALLBACK_RADV);
    CHECK(fb == GM_PM4_FB_UNSUPPORTED_USER_SGPR);

    radv_darwin_compute_pm4_v1 bad_scratch = pm4;
    bad_scratch.flags |= RADV_DARWIN_CS_PM4_F_USES_SCRATCH;
    CHECK(gm_pm4_compute_validate_aco(&bad_scratch, GM_PM4_GC_12_0_0_NAVI44, &fb) == GM_PM4_FALLBACK_RADV);
    CHECK(fb == GM_PM4_FB_SCRATCH_REQUIRED);

    radv_darwin_compute_pm4_v1 bad_dyn = pm4;
    bad_dyn.flags |= RADV_DARWIN_CS_PM4_F_LOADS_DYNAMIC_OFFSETS;
    CHECK(gm_pm4_compute_validate_aco(&bad_dyn, GM_PM4_GC_12_0_0_NAVI44, &fb) == GM_PM4_FALLBACK_RADV);
    CHECK(fb == GM_PM4_FB_UNSUPPORTED_USER_SGPR);

    /* 4. Dual-SKU Navi 48 (0x0C0001) Wave64 + indirect_descriptors + 2-SGPR VA cs_grid_size + KGQ cs_state=0. */
    radv_darwin_compute_pm4_v1 n48 = make_test_aco_pm4(GM_PM4_GC_12_0_1_NAVI48, 4u, 64u);
    n48.flags |= RADV_DARWIN_CS_PM4_F_USES_INDIRECT_DESC |
                 RADV_DARWIN_CS_PM4_F_USES_GRID_SIZE |
                 RADV_DARWIN_CS_PM4_F_USES_CS_STATE;
    n48.user_sgpr_locs.indirect_descriptors = (radv_darwin_user_sgpr_loc_v1){ 0, 1u };
    n48.user_sgpr_locs.cs_grid_size = (radv_darwin_user_sgpr_loc_v1){ 1, 2u };
    n48.user_sgpr_locs.cs_state = (radv_darwin_user_sgpr_loc_v1){ 3, 1u };

    gm_pm4_aco_bindings_t n48_binds;
    memset(&n48_binds, 0, sizeof(n48_binds));
    n48_binds.indirect_desc_va = 0x00000001CAFE0000ull;
    n48_binds.grid_size_va = 0x0000500000040000ull;
    n48_binds.is_indirect_dispatch = true;
    n48_binds.is_compute_queue = false;

    gm_pm4_compute_encoder_t enc48;
    CHECK(gm_pm4_compute_encoder_init_fixed(&enc48, GM_PM4_GC_12_0_1_NAVI48, ib, 256u) == GM_PM4_OK);
    CHECK(gm_pm4_compute_set_aco_shader(&enc48, &n48) == GM_PM4_OK);
    CHECK(gm_pm4_compute_encode_aco_user_sgprs(&enc48, &n48, &n48_binds, &fb) == GM_PM4_OK);
    CHECK(gm_pm4_compute_dispatch_indirect(&enc48, n48_binds.grid_size_va, false) == GM_PM4_OK);
    CHECK(gm_pm4_compute_encoder_finalize(&enc48) == GM_PM4_OK);

    CHECK(find_packet_pair(ib, enc48.len_dw, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 4u),
                           gm_gfx12_sh_reg_off(GM_R_00B900_COMPUTE_USER_DATA_0), &idx));
    CHECK(ib[idx + 2u] == 0xCAFE0000u);
    CHECK(ib[idx + 3u] == 0x00040000u && ib[idx + 4u] == 0x00005000u);
    CHECK(ib[idx + 5u] == 0u); /* cs_state KGQ */
    CHECK(find_packet_pair(ib, enc48.len_dw, gm_pm4_pkt3_compute(GM_PM4_OP_DISPATCH_INDIRECT, 2u),
                           0x00040000u, &idx));
    CHECK(ib[idx + 3u] == GM_GFX12_DISP_INITIATOR_W64);
}

static void test_gfx12_l2_preserving_barriers_interleave_and_steady_state(void) {
    radv_darwin_compute_pm4_v1 pm4 = make_test_aco_pm4(GM_PM4_GC_12_0_0_NAVI44, 2u, 32u);
    pm4.flags |= RADV_DARWIN_CS_PM4_F_USES_CS_STATE;
    pm4.user_sgpr_locs.descriptor_sets_enabled = 1u;
    pm4.user_sgpr_locs.descriptor_sets[0] = (radv_darwin_user_sgpr_loc_v1){ 0, 1u };
    pm4.user_sgpr_locs.cs_state = (radv_darwin_user_sgpr_loc_v1){ 1, 1u };

    gm_pm4_aco_bindings_t binds;
    memset(&binds, 0, sizeof(binds));
    binds.set_vas[0] = 0x0000000120000000ull;
    binds.set_valid_mask = 1u;
    binds.is_compute_queue = true;

    gm_pm4_compute_encoder_t enc;
    CHECK(gm_pm4_compute_encoder_init_growable(&enc, GM_PM4_GC_12_0_0_NAVI44, 256u, 8192u) == GM_PM4_OK);

    /* Simulate garnet_perf_bench steady-state: 100 serial dispatches over 4 MiB buffer. */
    uint32_t d1_len = 0u;
    gm_pm4_fallback_reason_t fb = GM_PM4_FB_NONE;
    for (uint32_t i = 0u; i < 100u; ++i) {
        if (i > 0u) {
            uint32_t boff = enc.len_dw;
            CHECK(gm_pm4_compute_emit_barrier(&enc, GM_PM4_BARRIER_BUFFER) == GM_PM4_OK);
            CHECK(enc.len_dw - boff == 10u);
            CHECK(enc.buf[boff + 0u] == 0xC0004600u && enc.buf[boff + 1u] == GM_GFX12_EVENT_WORD_CS_PARTIAL_FLUSH);
            CHECK(enc.buf[boff + 2u] == 0xC0065800u);
            CHECK(enc.buf[boff + 5u] == GM_GFX12_MEC_COHER_SIZE_HI);
            /* Must NOT flush/invalidate GL2 on intra-compute shader->shader barriers (0x180 only). */
            CHECK(enc.buf[boff + 9u] == GM_GCR_CNTL_COMPUTE_BUFFER);
            CHECK((enc.buf[boff + 9u] & (GM_GCR_GL2_WB | GM_GCR_GL2_INV | GM_GCR_GL1_INV | GM_GCR_GLM_WB | GM_GCR_GLM_INV)) == 0u);
        }
        CHECK(gm_pm4_compute_set_aco_shader(&enc, &pm4) == GM_PM4_OK);
        CHECK(gm_pm4_compute_encode_aco_user_sgprs(&enc, &pm4, &binds, &fb) == GM_PM4_OK);
        uint32_t pre_disp = enc.len_dw;
        CHECK(gm_pm4_compute_dispatch_direct(&enc, 16384u, 1u, 1u, false) == GM_PM4_OK);
        if (i == 0u) {
            d1_len = enc.len_dw;
            /* First dispatch must emit COMPUTE_DISPATCH_INTERLEAVE = 64 (matching RADV GFX12 preamble). */
            uint32_t idx = 0u;
            CHECK(find_packet_pair(enc.buf, d1_len, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, 1u),
                                   gm_gfx12_sh_reg_off(GM_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE), &idx));
            CHECK(enc.buf[idx + 2u] == GM_GFX12_COMPUTE_DISPATCH_INTERLEAVE_DEFAULT);
        } else {
            /* Subsequent identical dispatches emit ONLY 5-dw DISPATCH_DIRECT (all SH regs elided). */
            CHECK(enc.len_dw - pre_disp == 5u);
            CHECK(enc.buf[pre_disp + 4u] == GM_GFX12_DISP_INITIATOR_W32);
            CHECK((enc.buf[pre_disp + 4u] & GM_GFX12_DISP_PARTIAL_TG_EN) == 0u);
        }
    }
    CHECK(enc.dispatches_emitted == 100u);
    CHECK(enc.pgm_elisions == 99u);
    CHECK(enc.rsrc_elisions == 99u);
    CHECK(enc.threads_elisions == 99u);
    CHECK(enc.user_data_elisions == 198u); /* 2 SGPRs x 99 dispatches */

    /* Texture intra-compute barrier also stays L0-only on GFX12 unified GL2. */
    uint32_t tb_off = enc.len_dw;
    CHECK(gm_pm4_compute_emit_barrier(&enc, GM_PM4_BARRIER_TEXTURE) == GM_PM4_OK);
    CHECK(enc.buf[tb_off + 5u] == GM_GFX12_MEC_COHER_SIZE_HI);
    CHECK(enc.buf[tb_off + 9u] == GM_GCR_CNTL_COMPUTE_TEXTURE);
    CHECK((enc.buf[tb_off + 9u] & (GM_GCR_GL2_WB | GM_GCR_GL2_INV)) == 0u);

    /* Indirect dispatch barrier MUST emit GL2_WB (for CP system scope) WITHOUT GL2_INV. */
    uint32_t ib_off = enc.len_dw;
    CHECK(gm_pm4_compute_emit_barrier(&enc, GM_PM4_BARRIER_INDIRECT) == GM_PM4_OK);
    CHECK(enc.buf[ib_off + 5u] == GM_GFX12_MEC_COHER_SIZE_HI);
    CHECK(enc.buf[ib_off + 9u] == GM_GCR_CNTL_COMPUTE_INDIRECT);
    CHECK((enc.buf[ib_off + 9u] & GM_GCR_GL2_WB) != 0u);
    CHECK((enc.buf[ib_off + 9u] & GM_GCR_GL2_INV) == 0u);

    /* Device barrier preserves full 0x1C3F1 rinse with MEC COHER_SIZE_HI = 0xFF. */
    uint32_t db_off = enc.len_dw;
    CHECK(gm_pm4_compute_emit_barrier(&enc, GM_PM4_BARRIER_DEVICE) == GM_PM4_OK);
    CHECK(enc.buf[db_off + 5u] == GM_GFX12_MEC_COHER_SIZE_HI);
    CHECK(enc.buf[db_off + 9u] == GM_GCR_CNTL_DEVICE_FULL);

    CHECK(gm_pm4_compute_encoder_finalize(&enc) == GM_PM4_OK);
    gm_pm4_compute_encoder_destroy(&enc);
}

int main(void) {
    test_sha256_and_kill_switch();
    test_shader_cache_elf_vkbin_and_disk_corruption();
    test_compute_pm4_golden_and_dirty_elision();
    test_ws2d_eligibility_fallback_and_golden_ib();
    test_aco_compute_pm4_abi_and_user_sgpr_encoding();
    test_gfx12_l2_preserving_barriers_interleave_and_steady_state();

    printf("test_pm4_fastpath: %u checks, %u failed\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
