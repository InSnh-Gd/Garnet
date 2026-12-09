#!/usr/bin/env python3
"""Self-contained Linux tests for check-dep-abi.py OPT bit parity and PM4 layout checks."""

from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory


REPO = Path(__file__).resolve().parents[3]
CHECKER = REPO / "tools/rdna4/check-dep-abi.py"


def run(mesa, m2v, expected=None):
    result = subprocess.run(
        [sys.executable, str(CHECKER), "--mesa-dir", str(mesa), "--m2v-dir", str(m2v)],
        capture_output=True,
        text=True,
    )
    if expected is None:
        assert result.returncode == 0, result.stderr
    else:
        assert result.returncode != 0 and expected in result.stderr, (
            f"expected {expected!r} in stderr, got rc={result.returncode}, stderr={result.stderr!r}"
        )


def build_synthetic_m2v_header():
    xlate_v4 = (REPO / "src/garnet-metal/garnet_xlate_v4.h").read_text(encoding="utf-8")
    feats = re.findall(r"^#define\s+RDNA4X_V4_FEAT_(\w+)\s+\([^<]*<<\s*(\d+)\)", xlate_v4, re.M)
    opts = re.findall(r"^#define\s+RDNA4X_V4_OPT_(\w+)\s+\([^<]*<<\s*(\d+)\)", xlate_v4, re.M)
    lines = [
        "#define GARNETX_ABI_VERSION 4u",
        *[f"#define GARNETX_V4_FEAT_{name} (1ull << {bit})" for name, bit in feats],
        *[f"#define GARNETX_V4_OPT_{name} (1u << {bit})" for name, bit in opts],
        "",
        "typedef struct GarnetxV4VertexBufferLayout {",
        "    uint32_t buffer_index;",
        "    uint32_t stride;",
        "    uint32_t step_function;",
        "    uint32_t step_rate;",
        "} GarnetxV4VertexBufferLayout;",
        "",
        "typedef struct GarnetxV4VertexAttribute {",
        "    uint32_t attribute_index;",
        "    uint32_t format;",
        "    uint32_t offset;",
        "    uint32_t buffer_index;",
        "} GarnetxV4VertexAttribute;",
        "",
        "typedef struct GarnetxV4VertexDescriptor {",
        "    uint32_t struct_size;",
        "    uint32_t layout_count;",
        "    uint32_t attribute_count;",
        "    uint32_t reserved;",
        "    const GarnetxV4VertexBufferLayout *layouts;",
        "    const GarnetxV4VertexAttribute *attributes;",
        "} GarnetxV4VertexDescriptor;",
        "",
        "typedef struct GarnetxV4LinkedModule {",
        "    const uint8_t *symbol;",
        "    size_t symbol_len;",
        "    const uint8_t *air;",
        "    size_t air_len;",
        "} GarnetxV4LinkedModule;",
        "",
        "typedef struct GarnetxV4DeviceProfile {",
        "    uint32_t struct_size;",
        "    uint32_t version;",
        "    uint32_t api_version;",
        "    uint32_t max_push_constants_size;",
        "    uint32_t subgroup_size;",
        "    uint32_t min_subgroup_size;",
        "    uint32_t max_subgroup_size;",
        "    uint32_t max_compute_shared_memory_size;",
        "    uint32_t max_compute_workgroup_invocations;",
        "    uint32_t max_compute_workgroup_size_x;",
        "    uint32_t max_compute_workgroup_size_y;",
        "    uint32_t max_compute_workgroup_size_z;",
        "    uint32_t min_storage_buffer_offset_alignment;",
        "    uint32_t max_storage_buffer_range;",
        "    uint64_t feature_flags;",
        "    uint64_t reserved;",
        "} GarnetxV4DeviceProfile;",
        "",
        "typedef struct GarnetxV4CompileOptions {",
        "    uint32_t struct_size;",
        "    uint32_t version;",
        "    uint32_t flags;",
        "    uint32_t raster_samples;",
        "    uint32_t timeout_ms;",
        "    uint32_t color_format_count;",
        "    uint32_t color_formats[8];",
        "    uint32_t depth_format;",
        "    uint32_t stencil_format;",
        "    const GarnetxV4VertexDescriptor *vertex_descriptor;",
        "} GarnetxV4CompileOptions;",
        "",
        "uint32_t garnetx_abi_version(void);",
        "void garnetx_free(uint8_t *ptr, size_t len);",
        "int garnetx_v4_profile_fingerprint(const GarnetxV4DeviceProfile *profile, uint8_t *out_sha256, char *err, size_t err_len);",
        "int garnetx_v4_inspect_air(const uint8_t *air, size_t air_len, uint8_t **out_json, size_t *out_json_len, char *err, size_t err_len);",
        "int garnetx_v4_translate_stage(const uint8_t *air, size_t air_len, const uint8_t *entry_name, size_t entry_name_len, const GarnetxV4LinkedModule *linked, size_t nlinked, const GarnetxV4DeviceProfile *profile, const GarnetxV4CompileOptions *opts, uint8_t **out_spv, size_t *out_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);",
        "int garnetx_v4_translate_render(const uint8_t *vert_air, size_t vert_air_len, const uint8_t *vert_name, size_t vert_name_len, const uint8_t *frag_air, size_t frag_air_len, const uint8_t *frag_name, size_t frag_name_len, const GarnetxV4DeviceProfile *profile, const GarnetxV4CompileOptions *opts, uint8_t **out_vert_spv, size_t *out_vert_spv_len, uint8_t **out_frag_spv, size_t *out_frag_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);",
        "int garnetx_v4_specialize_spirv(const uint8_t *spv, size_t spv_len, const uint32_t *spec_ids, const uint32_t *spec_vals, size_t count, uint8_t **out_spv, size_t *out_spv_len, char *err, size_t err_len);",
        "int garnetx_v4_texture_word(uint32_t pixel_format, uint32_t swz_r, uint32_t swz_g, uint32_t swz_b, uint32_t swz_a, uint32_t *out_word);",
        "int garnetx_v4_sampler_word(uint32_t min_filter, uint32_t mag_filter, uint32_t mip_filter, uint32_t s_addr, uint32_t t_addr, uint32_t r_addr, uint32_t border_color, uint32_t normalized_coords, float lod_min_clamp, float lod_max_clamp, uint32_t max_anisotropy, uint32_t compare_func, uint32_t reduction_mode, uint32_t *out_word);",
        "",
    ]
    return "\n".join(lines)


def build_mesa_pm4_struct_header():
    return """
#define RADV_DARWIN_COMPUTE_MAX_SETS 32
struct radv_darwin_user_sgpr_loc_v1 {
    int8_t sgpr_idx;
    uint8_t num_sgprs;
};
struct radv_darwin_compute_user_sgpr_locs_v1 {
    uint32_t descriptor_sets_enabled;
    uint32_t reserved0;
    struct radv_darwin_user_sgpr_loc_v1 descriptor_sets[RADV_DARWIN_COMPUTE_MAX_SETS];
    struct radv_darwin_user_sgpr_loc_v1 indirect_descriptors;
    struct radv_darwin_user_sgpr_loc_v1 push_constants;
    struct radv_darwin_user_sgpr_loc_v1 inline_push_constants;
    struct radv_darwin_user_sgpr_loc_v1 dynamic_descriptors;
    struct radv_darwin_user_sgpr_loc_v1 dynamic_descriptors_offset_addr;
    struct radv_darwin_user_sgpr_loc_v1 cs_grid_size;
    struct radv_darwin_user_sgpr_loc_v1 cs_state;
    struct radv_darwin_user_sgpr_loc_v1 cs_sbt_descriptors;
};
struct radv_darwin_compute_pm4_v1 {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t code_va;
    uint32_t code_size;
    uint32_t exec_size;
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
    uint32_t compute_resource_limits;
    uint32_t compute_num_thread[3];
    uint32_t cs_local_size[3];
    uint32_t wave_size;
    uint32_t lds_size_bytes;
    uint32_t scratch_bytes_per_wave;
    uint32_t address32_hi;
    uint32_t num_user_sgprs;
    uint32_t push_constant_size;
    uint32_t num_sgprs;
    uint32_t num_vgprs;
    uint32_t flags;
    uint32_t gc_version;
    uint64_t inline_push_constant_mask;
    uint64_t pipeline_hash;
    struct radv_darwin_compute_user_sgpr_locs_v1 user_sgpr_locs;
    uint64_t reserved[4];
};
_Static_assert(sizeof(struct radv_darwin_compute_pm4_v1) == 240, "size");
_Static_assert(offsetof(struct radv_darwin_compute_pm4_v1, user_sgpr_locs) == 120, "off");
"""


def main():
    with TemporaryDirectory(prefix="check-dep-abi-opt-pm4-test.") as work:
        mesa = Path(work) / "mesa"
        m2v = Path(work) / "m2v"
        native_hdr = mesa / "include/darwin/rdna4_native_abi.h"
        native_hdr.parent.mkdir(parents=True)
        native_hdr.write_bytes((REPO / "src/garnet/src/GarnetNativeABI.h").read_bytes())

        winsys_dir = mesa / "src/amd/vulkan/winsys/amdgpu"
        winsys_dir.mkdir(parents=True)
        pm4_text = build_mesa_pm4_struct_header()
        pm4_h = winsys_dir / "radv_darwin_pm4.h"
        pm4_h.write_text(pm4_text, encoding="utf-8")

        m2v_hdr = m2v / "crates/garnetxlate/garnetxlate.h"
        m2v_hdr.parent.mkdir(parents=True)
        m2v_text = build_synthetic_m2v_header()
        m2v_hdr.write_text(m2v_text, encoding="utf-8")

        # 1. Positive pass with radv_darwin_pm4.h
        run(mesa, m2v)

        # 2. Fallback lookup in radv_darwin_pm4.c and radv_darwin_scanout.h
        pm4_h.unlink()
        pm4_c = winsys_dir / "radv_darwin_pm4.c"
        pm4_c.write_text(pm4_text, encoding="utf-8")
        run(mesa, m2v)
        pm4_c.unlink()
        scanout_h = winsys_dir / "radv_darwin_scanout.h"
        scanout_h.write_text(pm4_text, encoding="utf-8")
        run(mesa, m2v)

        # 3. Missing radv_darwin_compute_pm4_v1 fails clearly
        scanout_h.unlink()
        run(mesa, m2v, "radv_darwin_compute_pm4_v1")

        # 4. Field mismatch & wrong _Static_assert caught
        pm4_h.write_text(pm4_text.replace("uint64_t reserved[4];", "uint64_t reserved[3];"), encoding="utf-8")
        run(mesa, m2v, "radv_darwin_compute_pm4_v1 layout")
        pm4_h.write_text(pm4_text.replace("== 240", "== 232"), encoding="utf-8")
        run(mesa, m2v, "240")
        pm4_h.write_text(pm4_text, encoding="utf-8")

        # 5. OPT bit missing & bit mismatch caught
        m2v_hdr.write_text(
            re.sub(r"^#define GARNETX_V4_OPT_NATIVE_FASTPATH.*\n", "", m2v_text, flags=re.M),
            encoding="utf-8",
        )
        run(mesa, m2v, "GARNETX_V4_OPT_NATIVE_FASTPATH")

        m2v_hdr.write_text(
            m2v_text.replace("GARNETX_V4_OPT_RT_CURVES (1u << 3)", "GARNETX_V4_OPT_RT_CURVES (1u << 12)"),
            encoding="utf-8",
        )
        run(mesa, m2v, "translator v4 opt bit")

    print("check-dep-abi-opt-pm4-test: 9 checks passed")


if __name__ == "__main__":
    main()
