#!/usr/bin/env python3
"""test-fw-manifest.py — determinism, single-chip scoping, and compile verification
for src/garnet/tools/gen-fw-manifest.py and fw_table.cpp (GARNET_EMBED_FW=0).
"""

import hashlib
import os
import subprocess
import sys
import tempfile
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
GARNET_DIR = TESTS_DIR.parent
GEN_SCRIPT = GARNET_DIR / "tools" / "gen-fw-manifest.py"
SRC_DIR = GARNET_DIR / "src"

ALL_BLOBS = [
    "psp_14_0_3_sos.bin", "psp_14_0_3_ta.bin",
    "gc_12_0_1_imu.bin", "gc_12_0_1_pfp.bin", "gc_12_0_1_me.bin",
    "gc_12_0_1_mec.bin", "gc_12_0_1_uni_mes.bin", "gc_12_0_1_rlc.bin",
    "smu_14_0_3.bin", "sdma_7_0_1.bin",
    "psp_14_0_2_sos.bin", "psp_14_0_2_ta.bin",
    "gc_12_0_0_imu.bin", "gc_12_0_0_pfp.bin", "gc_12_0_0_me.bin",
    "gc_12_0_0_mec.bin", "gc_12_0_0_uni_mes.bin", "gc_12_0_0_rlc.bin",
    "smu_14_0_2.bin", "sdma_7_0_0.bin",
    "dcn_4_0_1_dmcub.bin", "vcn_5_0_0.bin",
]


def run(cmd, expect_ok=True):
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if expect_ok and proc.returncode != 0:
        raise AssertionError(
            f"command failed ({proc.returncode}): {' '.join(map(str, cmd))}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    if not expect_ok and proc.returncode == 0:
        raise AssertionError(f"command unexpectedly succeeded: {' '.join(map(str, cmd))}")
    return proc


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="garnet-fw-manifest-test-") as td:
        tmp = Path(td)
        fw_dir = tmp / "fw"
        fw_dir.mkdir()
        for idx, fname in enumerate(ALL_BLOBS):
            payload = bytes(((idx * 37 + b * 13) & 0xFF) for b in range(512 + idx * 19))
            (fw_dir / fname).write_bytes(payload)

        # 1. Determinism across two independent runs (both chips)
        c1 = tmp / "manifest1.c"
        s1 = tmp / "manifest1.sha256"
        c2 = tmp / "manifest2.c"
        s2 = tmp / "manifest2.sha256"

        run([sys.executable, str(GEN_SCRIPT), "--firmware-dir", str(fw_dir),
             "--chips", "navi48 navi44", "--out-c", str(c1), "--sha256-out", str(s1)])
        run([sys.executable, str(GEN_SCRIPT), "--firmware-dir", str(fw_dir),
             "--chips", "navi44,navi48", "--out-c", str(c2), "--sha256-out", str(s2)])

        assert c1.read_bytes() == c2.read_bytes(), "fw_manifest.c not deterministic across chip order"
        assert s1.read_bytes() == s2.read_bytes(), "manifest.sha256 not deterministic"

        # Verify mode passes on matching output
        run([sys.executable, str(GEN_SCRIPT), "--verify", "--firmware-dir", str(fw_dir),
             "--chips", "navi48 navi44", "--out-c", str(c1), "--sha256-out", str(s1)])

        # Verify manifest.sha256 matches Python hashlib for all 22 files
        sha_lines = [ln for ln in s1.read_text().splitlines() if ln.strip()]
        assert len(sha_lines) == 22, f"expected 22 sha256 lines, got {len(sha_lines)}"
        for ln in sha_lines:
            digest, fname = ln.split("  ", 1)
            actual = hashlib.sha256((fw_dir / fname).read_bytes()).hexdigest()
            assert digest == actual, f"digest mismatch for {fname}"

        # 2. Verify fails closed if a blob is mutated by 1 byte
        p = fw_dir / "psp_14_0_2_sos.bin"
        orig = p.read_bytes()
        p.write_bytes(bytes([orig[0] ^ 0x01]) + orig[1:])
        run([sys.executable, str(GEN_SCRIPT), "--verify", "--firmware-dir", str(fw_dir),
             "--chips", "navi48 navi44", "--out-c", str(c1)], expect_ok=False)
        p.write_bytes(orig)

        # 3. Single-chip build (CHIPS=navi44) leaves Navi 48 entries disabled (size 0, required 0)
        c_n44 = tmp / "manifest_n44.c"
        s_n44 = tmp / "manifest_n44.sha256"
        run([sys.executable, str(GEN_SCRIPT), "--firmware-dir", str(fw_dir),
             "--chips", "navi44", "--out-c", str(c_n44), "--sha256-out", str(s_n44)])
        n44_lines = [ln for ln in s_n44.read_text().splitlines() if ln.strip()]
        assert len(n44_lines) == 12, f"expected 12 sha256 lines for CHIPS=navi44, got {len(n44_lines)}"

        # 4. Compile generated fw_manifest.c + fw_table.cpp (-DGARNET_EMBED_FW=0) + small host harness
        cc = os.environ.get("CC", "clang")
        cxx = os.environ.get("CXX", "clang++")
        harness = tmp / "harness.cpp"
        harness.write_text(
            '#include <cassert>\n'
            '#include "amdgpu_asic.h"\n'
            '#include "fw/fw_table.h"\n'
            '#include "amd/garnet_fw_loader_pure.h"\n'
            'namespace amdgpu {\n'
            'void fw_table_publish_external(uint32_t chip, const garnet_fw::ExternalCache &cache);\n'
            'void fw_table_clear_external();\n'
            '}\n'
            'int main() {\n'
            '    const auto *n48 = amdgpu::asic_from_pci(0x1002, 0x7550);\n'
            '    const auto *n44 = amdgpu::asic_from_pci(0x1002, 0x7590);\n'
            '    assert(amdgpu::fw_is_externalized());\n'
            '    assert(!amdgpu::fw_chip_complete(n48));\n'
            '    assert(amdgpu::fw_chip_complete(n44));\n'
            '    amdgpu::asic_select(n44);\n'
            '    assert(amdgpu::fw_get(amdgpu::FwId::PSP_SOS)->data == nullptr);\n'
            '    assert(amdgpu::fw_get(amdgpu::FwId::PSP_SOS)->size == 0u);\n'
            '    garnet_fw::ExternalCache cache;\n'
            '    cache.init_zero();\n'
            '    static uint8_t dummy[64] = { 0x42 };\n'
            '    cache.slots[0] = { dummy, 64u, nullptr, 0u };\n'
            '    amdgpu::fw_table_publish_external(1u, cache);\n'
            '    assert(amdgpu::fw_get(amdgpu::FwId::PSP_SOS)->data == dummy);\n'
            '    assert(amdgpu::fw_get(amdgpu::FwId::PSP_SOS)->size == 64u);\n'
            '    amdgpu::fw_table_clear_external();\n'
            '    assert(amdgpu::fw_get(amdgpu::FwId::PSP_SOS)->data == nullptr);\n'
            '    return 0;\n'
            '}\n'
        )
        man_obj = tmp / "fw_manifest.o"
        bin_out = tmp / "fw_table_ext_test"
        run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-c", str(c_n44), "-o", str(man_obj)])
        run([
            cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-DGARNET_EMBED_FW=0",
            f"-I{SRC_DIR}", f"-I{SRC_DIR / 'amd'}",
            str(harness), str(SRC_DIR / "amd" / "amdgpu_asic.cpp"),
            str(SRC_DIR / "amd" / "fw_table.cpp"), str(man_obj),
            "-o", str(bin_out),
        ])
        run([str(bin_out)])

        # 5. If real firmware dir is provided on argv[1], verify deterministic manifest on real blobs too
        if len(sys.argv) > 1 and sys.argv[1] and Path(sys.argv[1]).is_dir():
            real_fw = Path(sys.argv[1])
            if (real_fw / "psp_14_0_2_sos.bin").is_file() and (real_fw / "psp_14_0_3_sos.bin").is_file():
                rc1 = tmp / "real1.c"
                rs1 = tmp / "real1.sha256"
                rc2 = tmp / "real2.c"
                rs2 = tmp / "real2.sha256"
                run([sys.executable, str(GEN_SCRIPT), "--firmware-dir", str(real_fw),
                     "--chips", "navi48 navi44", "--out-c", str(rc1), "--sha256-out", str(rs1)])
                run([sys.executable, str(GEN_SCRIPT), "--firmware-dir", str(real_fw),
                     "--chips", "navi48 navi44", "--out-c", str(rc2), "--sha256-out", str(rs2)])
                assert rc1.read_bytes() == rc2.read_bytes(), "real fw_manifest.c not deterministic"
                assert rs1.read_bytes() == rs2.read_bytes(), "real manifest.sha256 not deterministic"
                real_lines = [ln for ln in rs1.read_text().splitlines() if ln.strip()]
                assert len(real_lines) == 22, f"expected 22 real blobs, got {len(real_lines)}"
                print(f"ok    real firmware manifest deterministic ({len(real_lines)} blobs)")

    print("test-fw-manifest.py: ALL PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
