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
MESA_PM4_HEADER = "src/amd/vulkan/winsys/amdgpu/radv_darwin_pm4.h"
M2VRT_HEADER = "crates/garnet-m2vrt/garnet_m2vrt.h"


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
        kernel, runtime_hdr = mesa / MESA_HEADER, m2v / M2VRT_HEADER
        kernel.parent.mkdir(parents=True)
        runtime_hdr.parent.mkdir(parents=True)
        kernel_text = (mesa_src / MESA_HEADER).read_text()
        runtime_text = (m2v_src / M2VRT_HEADER).read_text()
        kernel.write_text(kernel_text)
        runtime_hdr.write_text(runtime_text)
        pm4_header = mesa / MESA_PM4_HEADER
        pm4_header.parent.mkdir(parents=True, exist_ok=True)
        for rel in ("radv_darwin_pm4.h", "radv_darwin_pm4.c", "radv_darwin_scanout.h"):
            src_pm4 = mesa_src / "src/amd/vulkan/winsys/amdgpu" / rel
            if src_pm4.is_file():
                (mesa / "src/amd/vulkan/winsys/amdgpu" / rel).write_text(src_pm4.read_text())
        if not any((mesa / "src/amd/vulkan/winsys/amdgpu" / r).is_file()
                   and "radv_darwin_compute_pm4_v1" in (mesa / "src/amd/vulkan/winsys/amdgpu" / r).read_text()
                   for r in ("radv_darwin_pm4.h", "radv_darwin_pm4.c", "radv_darwin_scanout.h")):
            pm4_header.write_text((REPO / "src/garnet-metal/core/gm_radv_darwin_abi.h").read_text())
        run(mesa, m2v)

        cases = (
            (r"(#define\s+GARNET_NATIVE_ABI_MINOR\s+)\d+u", r"\g<1>99u", "GARNET_NATIVE_ABI_MINOR"),
            (r"(#define\s+RDNA4N_SEQ_RING_VCN\s+)\([^\n]+?\)", r"\g<1>(1ull << 60)", "RDNA4N_SEQ_RING_VCN"),
            (r"(#define\s+RDNA4N_CAP_VM_PRT\s+)\([^\n]+?\)", r"\g<1>(1u << 3)", "RDNA4N_CAP_VM_PRT"),
            (r"(RDNA4N_SEL_BOCREATE_APP\s*=\s*)30", r"\g<1>40", "RDNA4N_SEL_BOCREATE_APP"),
            (r"(#define\s+RDNA4N_TIMELINE_MAX_DEPS\s+)8u", r"\g<1>4u", "RDNA4N_TIMELINE_MAX_DEPS"),
            (r"(#define\s+RDNA4N_MEM_SEQNO_RO_PAGE\s+)0x80000001u", r"\g<1>0x80000009u", "RDNA4N_MEM_SEQNO_RO_PAGE"),
            (r"(#define\s+RDNA4N_VRAM_PRESSURE_CRITICAL\s+)2u", r"\g<1>3u", "RDNA4N_VRAM_PRESSURE_CRITICAL"),
            (r"(#define\s+RDNA4N_CAP_TIMELINE_SYNCOBJ\s+)\(1u << 18\)", r"\g<1>(1u << 29)", "RDNA4N_CAP_TIMELINE_SYNCOBJ"),
            (r"(RDNA4N_SEL_UMQ_CREATE\s*=\s*)55", r"\g<1>58", "RDNA4N_SEL_UMQ_CREATE"),
            (r"(RDNA4N_STATIC_ASSERT\(sizeof\(struct rdna4n_info\) == )224,", r"\g<1>192,", "rdna4n_info"),
        )
        for pattern, replacement, expected in cases:
            content, count = re.subn(pattern, replacement, kernel_text, count=1)
            assert count == 1, pattern
            kernel.write_text(content)
            run(mesa, m2v, expected)
        kernel.write_text(kernel_text)

        # Header drift in crates/garnet-m2vrt/garnet_m2vrt.h must be caught.
        runtime_hdr.write_text(runtime_text.replace("GM2VRT_ABI_VERSION          1u", "GM2VRT_ABI_VERSION          9u"))
        run(mesa, m2v, "garnet_m2vrt.h drift")
        runtime_hdr.write_text(runtime_text)

        pm4_orig = pm4_header.read_text()
        pm4_header.write_text(pm4_orig.replace("uint64_t pipeline_hash;", "uint32_t pipeline_hash;"))
        run(mesa, m2v, "radv_darwin_compute_pm4_v1 layout")
        pm4_header.write_text(pm4_orig)

        # Legacy ABI v3 checkout layout must be explicitly rejected.
        m2v_v3 = Path(work) / "m2v-v3"
        v3_hdr = m2v_v3 / "garnetxlate/garnetxlate.h"
        v3_hdr.parent.mkdir(parents=True)
        v3_hdr.write_text("#define GARNETX_ABI_VERSION 3u\n")
        run(mesa, m2v_v3, "legacy ABI v3 checkout")

        # Consumer binding drift in garnet_m2vrt_loader.h must be caught.
        fixture = Path(work) / "consumer"
        for relative in ("tools/rdna4/check-dep-abi.py", "tools/rdna4/xlate-guard.sh",
                         "src/garnet/src/GarnetNativeABI.h",
                         "src/garnet-metal/garnet_m2vrt.h",
                         "src/garnet-metal/garnet_m2vrt_loader.h",
                         "src/garnet-metal/core/gm_radv_darwin_abi.h"):
            target = fixture / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes((REPO / relative).read_bytes())
        ldr = fixture / "src/garnet-metal/garnet_m2vrt_loader.h"
        ldr.write_text(ldr.read_text().replace('"gm2vrt_abi_version"', '"gm2vrt_bytes_free"'))
        run(mesa, m2v, "gm2vrt_abi_version", fixture / CHECKER.relative_to(REPO))
    print("check-dep-abi-test: 15 checks passed")


if __name__ == "__main__":
    main()
