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
    print("check-dep-abi-test: 9 checks passed")


if __name__ == "__main__":
    main()
