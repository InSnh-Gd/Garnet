#include "garnet_xlate_v5.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_v5_struct_defaults(void) {
    assert(RDNA4X_V5_ABI_VERSION == 5u);
    assert(sizeof(rdna4x_v5_device_profile_t) == 80u);
    assert(sizeof(rdna4x_v5_color_attachment_t) == 36u);
    assert(sizeof(rdna4x_v5_tessellation_desc_t) == 32u);
    assert(sizeof(rdna4x_v5_private_render_state_t) == 104u);
    assert(sizeof(rdna4x_v5_stage_spec_t) == 56u);
    assert(sizeof(rdna4x_v5_tile_desc_t) == 120u);
    assert(sizeof(rdna4x_v5_device_profile_t) % 8u == 0u);
    assert(sizeof(rdna4x_v5_private_render_state_t) % 8u == 0u);
    assert(sizeof(rdna4x_v5_tile_desc_t) % 8u == 0u);

    rdna4x_v4_device_profile_t v4;
    memset(&v4, 0, sizeof(v4));
    v4.struct_size = (uint32_t)sizeof(v4);
    v4.version = RDNA4X_V4_ABI_VERSION;
    v4.feature_flags = RDNA4X_V4_FEAT_SHADER_FLOAT16 | RDNA4X_V4_FEAT_MESH_SHADER;
    rdna4x_v5_device_profile_t v5;
    rdna4x_v5_profile_from_v4(&v5, &v4, 0x1234ull);
    assert(v5.struct_size == sizeof(rdna4x_v5_device_profile_t));
    assert(v5.version == RDNA4X_V5_ABI_VERSION);
    assert(v5.feature_flags_lo == v4.feature_flags);
    assert(v5.feature_flags_hi == 0x1234ull);

    rdna4x_v5_private_render_state_t prs;
    rdna4x_v5_private_render_state_init(&prs);
    assert(prs.struct_size == sizeof(rdna4x_v5_private_render_state_t));
    assert(prs.sample_mask == UINT64_MAX);
    assert(prs.sample_coverage_bits == 0x3F800000u);
    assert(prs.clip_distance_enable_mask == 0xFFu);
    assert(prs.explicit_visibility_group_id == RDNA4X_V5_NO_EXPLICIT_VIS_GROUP);

    rdna4x_v5_color_attachment_t ca;
    rdna4x_v5_color_attachment_init(&ca, 80u);
    assert(ca.pixel_format == 80u);
    assert(ca.src_rgb == 1u && ca.dst_rgb == 0u);
    assert(ca.write_mask == RDNA4X_V5_COLOR_WRITE_MASK_ALL);

    rdna4x_v5_color_attachment_init(&ca, 0u);
    assert(ca.write_mask == 0u);
}

static void test_runtime_facts_parse(void) {
    rdna4x_v5_runtime_facts_t f;

    const char *v4OnlyMeta = "{\"abi_version\":4,\"stages\":[]}";
    assert(rdna4x_v5_runtime_facts_parse(v4OnlyMeta, strlen(v4OnlyMeta), &f) == 0);
    assert(f.mask == 0ull);
    assert(f.nslots == 0u);

    const char *v5Meta =
        "{\"abi_version\":4,\"v5_payload_bytes\":2048,"
        "\"v5_runtime_facts\":{"
            "\"mask\":16777219,"
            "\"color_write_mask\":5,"
            "\"tile_imageblock_bytes\":64,"
            "\"tile_sized\":1,"
            "\"writes_depth\":1,"
            "\"reads_barycentric\":0,"
            "\"slots\":["
                "{\"fact\":0,\"stage\":1,\"class\":1,\"index\":3,\"flags\":0},"
                "{\"fact\":4,\"stage\":1,\"class\":2,\"index\":2,\"flags\":3702777}"
            "]"
        "}}";
    assert(rdna4x_v5_runtime_facts_parse(v5Meta, strlen(v5Meta), &f) == 0);
    assert(f.mask == 16777219ull);
    assert(f.color_write_mask == 5u);
    assert(f.tile_imageblock_bytes == 64u);
    assert(f.tile_sized == 1u);
    assert(f.writes_depth == 1u);
    assert(f.reads_barycentric == 0u);
    assert(f.payload_bytes == 2048u);
    assert(f.nslots == 2u);
    assert(f.slots[0].fact_bit == 0u && f.slots[0].stage == 1u &&
           f.slots[0].slot_class == 1u && f.slots[0].slot_index == 3u);
    assert(f.slots[1].fact_bit == 4u && f.slots[1].stage == 1u &&
           f.slots[1].slot_class == 2u && f.slots[1].slot_index == 2u &&
           f.slots[1].flags == 3702777u);

    const char *badMeta = "{\"abi_version\":4,\"v5_runtime_facts\":{";
    assert(rdna4x_v5_runtime_facts_parse(badMeta, strlen(badMeta), &f) == -1);
}

static void test_variant_json_and_cache_sha(void) {
    rdna4x_v5_variant_json_t j;
    rdna4x_v5_vj_begin(&j);
    rdna4x_v5_vj_bool(&j, "emulated_simdgroups", 1);
    rdna4x_v5_vj_bool(&j, "partial_threadgroups", 0); /* omitted */
    rdna4x_v5_vj_u32(&j, "kept_imageblock_bytes", 16u);
    const rdna4x_v5_fact_slot_t slots[2] = {
        { 0u, RDNA4X_V4_STAGE_FRAGMENT, RDNA4X_V4_SLOT_TEXTURE, 2u, 0u },
        { 0u, RDNA4X_V4_STAGE_VERTEX,   RDNA4X_V4_SLOT_TEXTURE, 0u, 0u },
    };
    rdna4x_v5_vj_slot_set(&j, "srgb_textures", slots, 2u);
    const uint32_t dropped[2] = { 1u, 3u };
    rdna4x_v5_vj_u32_set(&j, "dropped_colors", dropped, 2u);
    rdna4x_v5_vj_amp_draws(&j, 1, 0);
    assert(rdna4x_v5_vj_end(&j) == 0);
    const char *expected =
        "{\"emulated_simdgroups\":true,\"kept_imageblock_bytes\":16,"
        "\"srgb_textures\":[{\"stage\":\"Fragment\",\"class\":\"Texture\",\"index\":2},"
        "{\"stage\":\"Vertex\",\"class\":\"Texture\",\"index\":0}],"
        "\"dropped_colors\":[1,3],\"amplification_draws\":{\"layered\":true,\"viewports\":false}}";
    assert(strcmp(j.buf, expected) == 0);

    char shaA[65], shaB[65], shaC[65];
    rdna4x_v5_pipeline_cache_sha(shaA, "basekey123", j.buf, j.len);
    rdna4x_v5_pipeline_cache_sha(shaB, "basekey123", j.buf, j.len);
    rdna4x_v5_pipeline_cache_sha(shaC, "basekey123", "{}", 2u);
    assert(strlen(shaA) == 64u);
    assert(strcmp(shaA, shaB) == 0);
    assert(strcmp(shaA, shaC) != 0);

    /* RDNA4X_V5_FACT_SRGB_STORAGE bit & "srgb_storage" variant JSON key. */
    assert(RDNA4X_V5_FACT_SRGB_STORAGE == (UINT64_C(1) << 1));
    rdna4x_v5_variant_json_t js;
    rdna4x_v5_vj_begin(&js);
    const rdna4x_v5_fact_slot_t srgbStSlots[1] = {
        { 1u, RDNA4X_V4_STAGE_KERNEL, RDNA4X_V4_SLOT_TEXTURE, 4u, 0u },
    };
    rdna4x_v5_vj_slot_set(&js, "srgb_storage", srgbStSlots, 1u);
    assert(rdna4x_v5_vj_end(&js) == 0);
    assert(strcmp(js.buf, "{\"srgb_storage\":[{\"stage\":\"Kernel\",\"class\":\"Texture\",\"index\":4}]}") == 0);
}

static void test_kill_switch_and_v4_fallback(void) {
    assert(rdna4x_v5_variants_enabled(NULL) == 1);
    assert(rdna4x_v5_variants_enabled("") == 1);
    assert(rdna4x_v5_variants_enabled("1") == 1);
    assert(rdna4x_v5_variants_enabled("0") == 0);

    rdna4x_v4_xlib x4;
    memset(&x4, 0, sizeof(x4));
    rdna4x_v5_xlib x5;
    assert(rdna4x_v5_xlib_load(&x5, NULL) == 0);
    assert(x5.available == 0);
    assert(rdna4x_v5_xlib_load(&x5, &x4) == 0);
    assert(x5.available == 0);
}

int main(void) {
    test_v5_struct_defaults();
    test_runtime_facts_parse();
    test_variant_json_and_cache_sha();
    test_kill_switch_and_v4_fallback();
    printf("test-xlate-v5: OK\n");
    return 0;
}
