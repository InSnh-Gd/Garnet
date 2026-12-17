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
    mesa_env = os.environ.get("GARNET_MESA_SRC")
    m2v_env = os.environ.get("GARNET_M2V_SRC")
    mesa_src = Path(mesa_env) if mesa_env else None
    m2v_src = Path(m2v_env) if m2v_env else None
    with TemporaryDirectory(prefix="check-dep-abi-test.") as work:
        mesa, m2v = Path(work) / "mesa", Path(work) / "m2v"
        kernel, runtime_hdr = mesa / MESA_HEADER, m2v / M2VRT_HEADER
        kernel.parent.mkdir(parents=True)
        runtime_hdr.parent.mkdir(parents=True)
        if mesa_src and (mesa_src / MESA_HEADER).is_file():
            kernel_text = (mesa_src / MESA_HEADER).read_text(encoding="utf-8")
        else:
            kernel_text = (REPO / "src/garnet/src/GarnetNativeABI.h").read_text(encoding="utf-8")
        if m2v_src and (m2v_src / M2VRT_HEADER).is_file():
            runtime_text = (m2v_src / M2VRT_HEADER).read_text(encoding="utf-8")
        else:
            runtime_text = (REPO / "src/garnet-metal/garnet_m2vrt.h").read_text(encoding="utf-8")
        kernel.write_text(kernel_text, encoding="utf-8")
        runtime_hdr.write_text(runtime_text, encoding="utf-8")
        pm4_header = mesa / MESA_PM4_HEADER
        pm4_header.parent.mkdir(parents=True, exist_ok=True)
        if mesa_src:
            for rel in ("radv_darwin_pm4.h", "radv_darwin_pm4.c", "radv_darwin_scanout.h"):
                src_pm4 = mesa_src / "src/amd/vulkan/winsys/amdgpu" / rel
                if src_pm4.is_file():
                    (mesa / "src/amd/vulkan/winsys/amdgpu" / rel).write_text(src_pm4.read_text(encoding="utf-8"), encoding="utf-8")
        if not any((mesa / "src/amd/vulkan/winsys/amdgpu" / r).is_file()
                   and "radv_darwin_compute_pm4_v1" in (mesa / "src/amd/vulkan/winsys/amdgpu" / r).read_text(encoding="utf-8")
                   for r in ("radv_darwin_pm4.h", "radv_darwin_pm4.c", "radv_darwin_scanout.h")):
            pm4_header.write_text((REPO / "src/garnet-metal/core/gm_radv_darwin_abi.h").read_text(encoding="utf-8"), encoding="utf-8")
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
            kernel.write_text(content, encoding="utf-8")
            run(mesa, m2v, expected)
        kernel.write_text(kernel_text, encoding="utf-8")

        # Header drift in crates/garnet-m2vrt/garnet_m2vrt.h must be caught.
        runtime_hdr.write_text(
            runtime_text.replace("GM2VRT_ABI_VERSION          2u", "GM2VRT_ABI_VERSION          9u"),
            encoding="utf-8",
        )
        run(mesa, m2v, "garnet_m2vrt.h drift")
        runtime_hdr.write_text(runtime_text, encoding="utf-8")

        pm4_orig = pm4_header.read_text(encoding="utf-8")
        pm4_header.write_text(pm4_orig.replace("uint64_t pipeline_hash;", "uint32_t pipeline_hash;"), encoding="utf-8")
        run(mesa, m2v, "radv_darwin_compute_pm4_v1 layout")
        pm4_header.write_text(pm4_orig, encoding="utf-8")

        # Legacy ABI v3 and retired crates/garnetxlate checkouts must be explicitly rejected.
        m2v_v3 = Path(work) / "m2v-v3"
        v3_hdr = m2v_v3 / "garnetxlate/garnetxlate.h"
        v3_hdr.parent.mkdir(parents=True)
        v3_hdr.write_text("#define GARNETX_ABI_VERSION 3u\n", encoding="utf-8")
        run(mesa, m2v_v3, "legacy ABI v3 checkout")

        m2v_v4 = Path(work) / "m2v-v4"
        v4_hdr = m2v_v4 / "crates/garnetxlate/garnetxlate.h"
        v4_hdr.parent.mkdir(parents=True)
        v4_hdr.write_text("#define GARNETX_ABI_VERSION 4u\n", encoding="utf-8")
        run(mesa, m2v_v4, "retired crates/garnetxlate checkout")

        # Consumer binding drift in garnet_m2vrt_loader.h & garnet_m2vrt_bind.h must be caught.
        fixture = Path(work) / "consumer"
        for relative in ("tools/rdna4/check-dep-abi.py", "tools/rdna4/m2vrt-guard.sh",
                         "src/garnet/src/GarnetNativeABI.h",
                         "src/garnet-metal/garnet_m2vrt.h",
                         "src/garnet-metal/garnet_m2vrt_loader.h",
                         "src/garnet-metal/garnet_m2vrt_bind.h",
                         "src/garnet-metal/core/gm_radv_darwin_abi.h"):
            target = fixture / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes((REPO / relative).read_bytes())
        ldr = fixture / "src/garnet-metal/garnet_m2vrt_loader.h"
        ldr_orig = ldr.read_text(encoding="utf-8")
        ldr.write_text(ldr_orig.replace('"gm2vrt_device_quiesce"', '"gm2vrt_bytes_free"'), encoding="utf-8")
        run(mesa, m2v, "gm2vrt_device_quiesce", fixture / CHECKER.relative_to(REPO))
        ldr.write_text(ldr_orig, encoding="utf-8")

        bind = fixture / "src/garnet-metal/garnet_m2vrt_bind.h"
        bind.write_text(
            bind.read_text(encoding="utf-8").replace('"gm2vrt_shader_translate_stage"', '"garnetx_v4_translate_stage"'),
            encoding="utf-8",
        )
        run(mesa, m2v, "retired garnetx_*", fixture / CHECKER.relative_to(REPO))
    print("check-dep-abi-test: 17 checks passed")


if __name__ == "__main__":
    main()
