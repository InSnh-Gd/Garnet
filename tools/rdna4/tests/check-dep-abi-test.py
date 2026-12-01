#!/usr/bin/env python3
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory


REPO = Path(__file__).resolve().parents[3]
CHECKER = REPO / "tools/rdna4/check-dep-abi.py"
MESA_HEADER = "include/darwin/rdna4_native_abi.h"
M2V_HEADER = "garnetxlate/garnetxlate.h"


def run(mesa, m2v, expected=None, checker=CHECKER):
    result = subprocess.run(
        [sys.executable, str(checker), "--mesa-dir", str(mesa), "--m2v-dir", str(m2v)],
        capture_output=True,
        text=True,
    )
    if expected is None:
        assert result.returncode == 0, result.stderr
    else:
        assert result.returncode != 0 and expected in result.stderr, result


def main():
    mesa_src = Path(os.environ["GARNET_MESA_SRC"])
    m2v_src = Path(os.environ["GARNET_M2V_SRC"])
    with TemporaryDirectory(prefix="check-dep-abi-test.") as work:
        mesa, m2v = Path(work) / "mesa", Path(work) / "m2v"
        kernel, translator = mesa / MESA_HEADER, m2v / M2V_HEADER
        kernel.parent.mkdir(parents=True)
        translator.parent.mkdir(parents=True)
        kernel_text = (mesa_src / MESA_HEADER).read_text()
        translator_text = (m2v_src / M2V_HEADER).read_text()
        kernel.write_text(kernel_text)
        translator.write_text(translator_text)
        icb = m2v / "src/passes/icb_stage.rs"
        icb.parent.mkdir(parents=True)
        icb.write_bytes((m2v_src / "src/passes/icb_stage.rs").read_bytes())
        run(mesa, m2v)

        cases = (
            (r"(#define\s+RDNA4N_ABI_MINOR\s+)[1-9]\d*u", r"\g<1>0u", "RDNA4N_ABI_MINOR"),
            (r"(#define\s+RDNA4N_SEQ_RING_VCN\s+)\([^\n]+?\)", r"\g<1>(1ull << 60)", "RDNA4N_SEQ_RING_VCN"),
            (r"(#define\s+RDNA4N_CAP_VM_PRT\s+)\([^\n]+?\)", r"\g<1>(1u << 3)", "RDNA4N_CAP_VM_PRT"),
            (r"(RDNA4N_SEL_BOCREATE_APP\s*=\s*)30", r"\g<1>40", "RDNA4N_SEL_BOCREATE_APP"),
            (r"(#define\s+RDNA4N_SCAN_MAX_SLOTS\s+)3u", r"\g<1>1u", "RDNA4N_SCAN_MAX_SLOTS"),
        )
        for pattern, replacement, expected in cases:
            content, count = re.subn(pattern, replacement, kernel_text, count=1)
            assert count == 1, pattern
            kernel.write_text(content)
            run(mesa, m2v, expected)
        kernel.write_text(kernel_text)

        translator.write_text(translator_text.replace("int garnetx_translate_stage3(", "void garnetx_translate_stage3("))
        run(mesa, m2v, "garnetx_translate_stage3")
        translator.write_text(translator_text.replace("int garnetx_lower_icb_stage(", "int missing_lower_icb_stage("))
        run(mesa, m2v, "garnetx_lower_icb_stage")
        translator.write_text(translator_text)

        fixture = Path(work) / "consumer"
        for relative in ("tools/rdna4/check-dep-abi.py", "tools/rdna4/xlate-guard.sh",
                         "src/garnet/src/GarnetNativeABI.h", *(
                             f"src/garnet-metal/{name}" for name in (
                                 "garnet_xlate.h", "garnet_metal_internal.h", "garnet_shaders.m",
                                 "garnet_rt_runtime.m", "garnet_mesh.m", "garnet_query_caps.h"))):
            target = fixture / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes((REPO / relative).read_bytes())
        shaders = fixture / "src/garnet-metal/garnet_shaders.m"
        shaders.write_text(re.sub(r'"garnetx_(detect_stage|list_exported_symbols)"',
                                  lambda match: ('"garnetx_list_exported_symbols"'
                                                 if match[1] == "detect_stage" else '"garnetx_detect_stage"'),
                                  shaders.read_text()))
        run(mesa, m2v, "RDNA4XL binding", fixture / CHECKER.relative_to(REPO))

        # ABI v4 checkout layout (crates/garnetxlate/garnetxlate.h, no src/passes/icb_stage.rs)
        m2v_v4 = Path(work) / "m2v-v4"
        v4_hdr = m2v_v4 / "crates/garnetxlate/garnetxlate.h"
        v4_hdr.parent.mkdir(parents=True)
        v4_header_text = """
#define GARNETX_ABI_VERSION 4u
typedef struct GarnetxV4LinkedModule {
    const uint8_t *symbol;
    size_t symbol_len;
    const uint8_t *air;
    size_t air_len;
} GarnetxV4LinkedModule;
typedef struct GarnetxV4DeviceProfile {
    uint32_t struct_size;
    uint32_t version;
    uint32_t api_version;
    uint32_t max_push_constants_size;
    uint32_t subgroup_size;
    uint32_t min_subgroup_size;
    uint32_t max_subgroup_size;
    uint32_t max_compute_shared_memory_size;
    uint32_t max_compute_workgroup_invocations;
    uint32_t max_compute_workgroup_size_x;
    uint32_t max_compute_workgroup_size_y;
    uint32_t max_compute_workgroup_size_z;
    uint32_t min_storage_buffer_offset_alignment;
    uint32_t max_storage_buffer_range;
    uint64_t feature_flags;
    uint64_t reserved;
} GarnetxV4DeviceProfile;
typedef struct GarnetxV4VertexBufferLayout {
    uint32_t buffer_index;
    uint32_t stride;
    uint32_t step_function;
    uint32_t step_rate;
} GarnetxV4VertexBufferLayout;
typedef struct GarnetxV4VertexAttribute {
    uint32_t attribute_index;
    uint32_t format;
    uint32_t offset;
    uint32_t buffer_index;
} GarnetxV4VertexAttribute;
typedef struct GarnetxV4VertexDescriptor {
    uint32_t struct_size;
    uint32_t layout_count;
    uint32_t attribute_count;
    uint32_t reserved;
    const GarnetxV4VertexBufferLayout *layouts;
    const GarnetxV4VertexAttribute *attributes;
} GarnetxV4VertexDescriptor;
typedef struct GarnetxV4CompileOptions {
    uint32_t struct_size;
    uint32_t version;
    uint32_t flags;
    uint32_t raster_samples;
    uint32_t timeout_ms;
    uint32_t color_format_count;
    uint32_t color_formats[8];
    uint32_t depth_format;
    uint32_t stencil_format;
    const GarnetxV4VertexDescriptor *vertex_descriptor;
} GarnetxV4CompileOptions;
uint32_t garnetx_abi_version(void);
void garnetx_free(uint8_t *ptr, size_t len);
int garnetx_v4_profile_fingerprint(const GarnetxV4DeviceProfile *profile, uint8_t *out_sha256, char *err, size_t err_len);
int garnetx_v4_inspect_air(const uint8_t *air, size_t air_len, uint8_t **out_json, size_t *out_json_len, char *err, size_t err_len);
int garnetx_v4_translate_stage(const uint8_t *air, size_t air_len, const uint8_t *entry_name, size_t entry_name_len, const GarnetxV4LinkedModule *linked, size_t nlinked, const GarnetxV4DeviceProfile *profile, const GarnetxV4CompileOptions *opts, uint8_t **out_spv, size_t *out_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
int garnetx_v4_translate_render(const uint8_t *vert_air, size_t vert_air_len, const uint8_t *vert_name, size_t vert_name_len, const uint8_t *frag_air, size_t frag_air_len, const uint8_t *frag_name, size_t frag_name_len, const GarnetxV4DeviceProfile *profile, const GarnetxV4CompileOptions *opts, uint8_t **out_vert_spv, size_t *out_vert_spv_len, uint8_t **out_frag_spv, size_t *out_frag_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
int garnetx_v4_specialize_spirv(const uint8_t *spv, size_t spv_len, const uint32_t *spec_ids, const uint32_t *spec_vals, size_t count, uint8_t **out_spv, size_t *out_spv_len, char *err, size_t err_len);
int garnetx_v4_texture_word(uint32_t pixel_format, uint32_t swz_r, uint32_t swz_g, uint32_t swz_b, uint32_t swz_a, uint32_t *out_word);
int garnetx_v4_sampler_word(uint32_t min_filter, uint32_t mag_filter, uint32_t mip_filter, uint32_t s_addr, uint32_t t_addr, uint32_t r_addr, uint32_t border_color, uint32_t normalized_coords, float lod_min_clamp, float lod_max_clamp, uint32_t max_anisotropy, uint32_t compare_func, uint32_t reduction_mode, uint32_t *out_word);
#define GARNETX_V4_FEAT_COOPERATIVE_MATRIX (1ull << 31)
#define GARNETX_V4_FEAT_SHADER_BFLOAT16 (1ull << 32)
#define GARNETX_V4_FEAT_SHADER_FLOAT8 (1ull << 33)
int garnetx_v4_translate_matmul2d(const uint8_t *air, size_t air_len, const uint8_t *entry_name, size_t entry_name_len, const GarnetxV4DeviceProfile *profile, uint8_t **out_spv, size_t *out_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
"""
        v4_hdr.write_text(v4_header_text)
        run(mesa, m2v_v4)
        v4_hdr.write_text(v4_header_text.replace("int garnetx_v4_specialize_spirv(", "void garnetx_v4_specialize_spirv("))
        run(mesa, m2v_v4, "garnetx_v4_specialize_spirv")
        v4_hdr.write_text(v4_header_text.replace("int garnetx_v4_translate_matmul2d(", "void garnetx_v4_translate_matmul2d("))
        run(mesa, m2v_v4, "garnetx_v4_translate_matmul2d")
        v4_hdr.write_text(v4_header_text.replace("(1ull << 31)", "(1ull << 30)"))
        run(mesa, m2v_v4, "COOPERATIVE_MATRIX")
        v4_hdr.write_text(v4_header_text.replace("uint64_t feature_flags;", "uint32_t feature_flags;"))
        run(mesa, m2v_v4, "rdna4x_v4_device_profile_t")
        v4_hdr.write_text(v4_header_text.replace("#define GARNETX_ABI_VERSION 4u", "#define GARNETX_ABI_VERSION 5u"))
        run(mesa, m2v_v4, "GARNETX_ABI_VERSION")
    print("check-dep-abi-test: 15 checks passed")


if __name__ == "__main__":
    main()
