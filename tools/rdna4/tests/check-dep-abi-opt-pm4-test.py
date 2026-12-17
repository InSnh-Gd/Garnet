#!/usr/bin/env python3
"""Self-contained Linux tests for check-dep-abi.py PM4 layout and pure gm2vrt ABI v2 checks."""

from pathlib import Path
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

        m2v_hdr = m2v / "crates/garnet-m2vrt/garnet_m2vrt.h"
        m2v_hdr.parent.mkdir(parents=True)
        m2v_text = (REPO / "src/garnet-metal/garnet_m2vrt.h").read_text(encoding="utf-8")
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

        # 5. garnet_m2vrt.h drift & ABI version mismatch caught
        m2v_hdr.write_text(
            m2v_text.replace("#define GM2VRT_ABI_VERSION          2u", "#define GM2VRT_ABI_VERSION          9u"),
            encoding="utf-8",
        )
        run(mesa, m2v, "garnet_m2vrt.h drift")

    print("check-dep-abi-opt-pm4-test: 8 checks passed")


if __name__ == "__main__":
    main()
