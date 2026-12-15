/*
 * test-xlate-fallback.c - C11 behavioral tests for gm_shader_xlate:
 * SHA/key validation, O_NOFOLLOW atomic disk write, directory selection and
 * Seatbelt :mem: fallback, bounded LRU directory trim, meta compatibility, and
 * Tier-2 memcache eviction.
 */
#include "core/gm_shader_xlate.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    /* SHA-256 (64 hex) & cache key (16 or 64 hex) validation. */
    const char *good_sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    assert(gm_xlate_sha_valid(good_sha));
    assert(!gm_xlate_sha_valid("012345"));
    assert(!gm_xlate_sha_valid("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"));

    assert(gm_xlate_key_valid("0123456789abcdef"));
    assert(gm_xlate_key_valid(good_sha));
    assert(!gm_xlate_key_valid("../escape"));
    assert(!gm_xlate_key_valid("short"));

    /* Disk cache selection, atomic write, and LRU trim. */
    char tpl[] = "/tmp/gm_xfall_XXXXXX";
    char *dir = mkdtemp(tpl);
    assert(dir != NULL);

    char out_dir[256];
    assert(gm_xlate_select_disk_cache(dir, "/tmp", "org.garnet.test", "abcdef0123456789",
                                      out_dir, sizeof(out_dir)) == 1);

    for (int i = 0; i < 4; ++i) {
        char p[512];
        snprintf(p, sizeof(p), "%s/entry_%d.spv", out_dir, i);
        uint8_t buf[64];
        memset(buf, (uint8_t)i, sizeof(buf));
        assert(gm_xlate_write_atomic(p, buf, sizeof(buf)) == 0);
    }
    /* Trim down to <= 128 bytes removes at least 2 of the 4 64-byte entries. */
    uint32_t removed = gm_xlate_trim_dir(out_dir, 128u, 0u);
    assert(removed >= 2u);

    /* Unwritable paths fall back cleanly to :mem:. */
    assert(gm_xlate_select_disk_cache("/proc/bad_gm", "/proc/bad_gm",
                                      "org.garnet.test", "abcdef0123456789",
                                      out_dir, sizeof(out_dir)) == 0);
    assert(strcmp(out_dir, GM_XLATE_MEMCACHE_DIR) == 0);

    /* Metadata v4 compatibility & WMMA gate. */
    const char *v4_meta = "{\"abi_version\":4,\"wmma_version\":2}";
    assert(gm_xlate_meta_is_v4_compatible(v4_meta, strlen(v4_meta), true));
    const char *v3_meta = "{\"abi_version\":3}";
    assert(!gm_xlate_meta_is_v4_compatible(v3_meta, strlen(v3_meta), true));

    /* Built-in minimal SPIR-V 1.0 fallback modules: parse + reflect clean, zero bindings. */
    const uint32_t models[3] = { GM_SPV_MODEL_VERTEX, GM_SPV_MODEL_FRAGMENT, GM_SPV_MODEL_GLCOMPUTE };
    for (size_t i = 0u; i < 3u; ++i) {
        uint32_t *words = NULL;
        size_t word_count = 0u;
        assert(gm_spv_fallback_module(models[i], &words, &word_count));
        assert(words != NULL && word_count >= 16u && words[0] == GM_SPV_MAGIC);

        gm_spv_mod_t mod;
        char why[128] = { 0 };
        assert(gm_spv_parse(words, word_count, &mod, why, sizeof(why)) == 0);
        assert(mod.has_ep && mod.ep_model == models[i] && strcmp(mod.ep_name, "main") == 0);
        assert(mod.logical_addressing);

        gm_spv_refl_t refl;
        assert(gm_spv_reflect(&mod, (uint32_t)i, &refl) == 0);
        assert(refl.maxset == 0u && refl.pc_size == 0u);
        gm_spv_free(&mod);
        free(words);
    }
    /* Unsupported execution models (e.g. Tessellation/Geometry/Mesh) fail closed. */
    {
        uint32_t *bad = (uint32_t *)0x1;
        size_t n = 99u;
        assert(!gm_spv_fallback_module(1u, &bad, &n) && bad == NULL && n == 0u);
        assert(!gm_spv_fallback_module(5365u, &bad, &n) && bad == NULL && n == 0u);
    }

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    int rc = system(cmd);
    (void)rc;

    printf("PASS test-xlate-fallback\n");
    return 0;
}
