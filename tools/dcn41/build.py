#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors
"""Build, unit-test, mutant-control, C++17, and Mach-O kext verifier for src/dcn41."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True

import dcn41lib as L

STRICT_C11_FLAGS = [
    "-std=c11",
    "-O1",
    "-g",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-Wshadow",
    "-Wcast-align",
    "-Wstrict-prototypes",
    "-Wmissing-prototypes",
    "-Wvla",
    "-Wconversion",
    "-Wno-sign-conversion",
    "-fsanitize=address,undefined",
    "-fno-omit-frame-pointer",
    "-fno-sanitize-recover=all",
]

CORE_SRCS = [
    "dcn41_core.c",
    "dcn41_irq.c",
    "dcn41_hubp.c",
    "dcn41_otg.c",
]

UNIT_SUITES = [
    ("test_dcn41", CORE_SRCS + ["tests/test_dcn41.c"]),
    ("test_dcn41_dmub", CORE_SRCS + ["dcn41_dmub.c", "tests/test_dcn41_dmub.c"]),
    ("test_dcn41_modes", ["dcn41_core.c", "tests/test_dcn41_modes.c"]),
    ("test_dcn41_allow", ["dcn41_allow.c", "tests/test_dcn41_allow.c"]),
    ("test_dcn41_otg_timing", CORE_SRCS + ["dcn41_otg_timing.c", "tests/test_dcn41_otg_timing.c"]),
    ("test_dcn41_hdmi_frl", ["dcn41_allow.c", "dcn41_hdmi_frl.c", "tests/test_dcn41_hdmi_frl.c"]),
]


def _toolchain_root():
    """Locate build-toolchain in the repo root or main git worktree."""
    direct = L.ROOT / "build-toolchain"
    if direct.is_dir():
        return direct
    proc = subprocess.run(
        ["git", "-C", str(L.ROOT), "rev-parse", "--git-common-dir"],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode == 0:
        common = Path(proc.stdout.strip())
        if not common.is_absolute():
            common = (L.ROOT / common).resolve()
        candidate = common.parent / "build-toolchain"
        if candidate.is_dir():
            return candidate
    return direct


def discover_tools():
    tc_root = _toolchain_root()
    kext_cc = os.environ.get("KEXT_CC", "").strip() or L.CLANG
    mksdk = Path(os.environ["MKSDK"]) if os.environ.get("MKSDK") else (tc_root / "sdk")
    objdump_env = os.environ.get("OBJDUMP", "").strip()
    if objdump_env and not (sys.platform.startswith("linux") and Path(objdump_env).name == "objdump"):
        objdump = objdump_env
    else:
        objdump = shutil.which("llvm-objdump") or objdump_env or shutil.which("objdump")

    if sys.platform == "darwin":
        ld_bin = "/usr/bin/ld"
        nm_bin = "/usr/bin/nm"
        lipo_bin = "/usr/bin/lipo"
    else:
        cctools = tc_root / "cctools" / "bin"
        ld_bin = os.environ.get("KEXT_LD", "").strip() or str(cctools / "x86_64-apple-darwin-ld")
        nm_cand = cctools / "x86_64-apple-darwin-nm"
        lipo_cand = cctools / "x86_64-apple-darwin-lipo"
        nm_bin = str(nm_cand) if nm_cand.is_file() else (shutil.which("llvm-nm") or "llvm-nm")
        lipo_bin = str(lipo_cand) if lipo_cand.is_file() else (shutil.which("llvm-lipo") or "llvm-lipo")

    return {
        "kext_cc": kext_cc,
        "mksdk": mksdk,
        "objdump": objdump,
        "ld": ld_bin,
        "nm": nm_bin,
        "lipo": lipo_bin,
    }


def _dcn41_c_sources():
    return sorted(L.SRC.glob("*.c"))


def cmd_regs():
    artifacts = [
        ("gen_regs.py", L.SRC / "dcn41_regs.h"),
        ("gen_dmub_layout.py", L.SRC / "dcn41_dmub_layout.h"),
        ("gen_census.py", L.SRC / "dcn41_census.tsv"),
        ("gen_allow.py", L.SRC / "dcn41_allow_ranges.h"),
    ]
    if L.OFFSET_H.is_file():
        for script, _ in artifacts:
            res = L.run([sys.executable, str(L.HERE / script), "--check"], f"regs:{script}")
            L.check(res, f"regs:{script}")
        print("regs: 4/4 generators matched checked-in artifacts")
    else:
        for _, path in artifacts:
            if not path.is_file() or path.stat().st_size == 0:
                raise SystemExit(f"regs: missing or empty artifact {path}")
        print("regs: offline check passed (4/4 register/table artifacts non-empty)")

    edid_paths = [L.ROOT / "edid-capture.txt", L.SRC / "edid-capture.txt"]
    if any(p.is_file() for p in edid_paths):
        res = L.run([sys.executable, str(L.HERE / "gen_modes.py"), "--check"], "regs:gen_modes.py")
        L.check(res, "regs:gen_modes.py")
        print("regs: gen_modes.py --check passed")
    else:
        for name in ("dcn41_modes.h", "dcn41_modes.tsv"):
            path = L.SRC / name
            if not path.is_file() or path.stat().st_size == 0:
                raise SystemExit(f"regs: missing or empty mode artifact {path}")
        print("regs: offline check passed (dcn41_modes.h, dcn41_modes.tsv non-empty)")


def cmd_unit():
    out_dir = L.BUILD / "unit"
    out_dir.mkdir(parents=True, exist_ok=True)
    for name, srcs in UNIT_SUITES:
        exe = out_dir / name
        cmd = [L.CLANG] + STRICT_C11_FLAGS + [f"-I{L.SRC}"] + [str(L.SRC / s) for s in srcs] + ["-o", str(exe)]
        L.check(L.run(cmd, f"compile:{name}"), f"compile:{name}")
        res = L.check(L.run([str(exe)], f"run:{name}"), f"run:{name}")
        print(res.stdout.strip())


def _mutate_swallow_smu(text):
    pattern = re.compile(
        r"(\{\s*0x[0-9a-fA-F]+u,\s*)(0x[0-9a-fA-F]+u)(,\s*\d+u,\s*\"[^\"]+\"\s*\},(?:\s*/\*[^\n]*\*/)?\s*\n\};)"
    )
    updated, count = pattern.subn(r"\g<1>0x00020000u\g<3>", text, count=1)
    if count != 1 or updated == text:
        raise SystemExit("allowcontrol: swallow-smu failed to mutate dcn41_allow_ranges.h")
    return updated


def _mutate_no_hard_deny(text):
    pattern = re.compile(r"(\{\s*)0x00000000u(\s*,\s*)0x000000ffu(\s*,)")
    updated, count = pattern.subn(r"\g<1>0xfffffffeu\g<2>0xffffffffu\g<3>", text, count=1)
    if count != 1 or updated == text:
        raise SystemExit("allowcontrol: no-hard-deny failed to mutate dcn41_allow_ranges.h")
    return updated


def cmd_allowcontrol():
    base_dir = L.BUILD / "allowctl"
    mutants = [
        ("swallow-smu", _mutate_swallow_smu),
        ("no-hard-deny", _mutate_no_hard_deny),
    ]
    for label, mutator in mutants:
        work = base_dir / label
        if work.exists():
            shutil.rmtree(work)
        work.mkdir(parents=True, exist_ok=True)

        for src in list(L.SRC.glob("*.c")) + list(L.SRC.glob("*.h")):
            shutil.copy2(src, work / src.name)
        shutil.copy2(L.SRC / "tests" / "test_dcn41_allow.c", work / "test_dcn41_allow.c")

        ranges_h = work / "dcn41_allow_ranges.h"
        orig = ranges_h.read_text(encoding="utf-8")
        mutated = mutator(orig)
        if mutated == orig:
            raise SystemExit(f"allowcontrol:{label}: mutation produced identical file")
        ranges_h.write_text(mutated, encoding="utf-8")

        exe = work / "test_dcn41_allow"
        cmd = [
            L.CLANG,
            *STRICT_C11_FLAGS,
            f"-I{work}",
            str(work / "dcn41_allow.c"),
            str(work / "test_dcn41_allow.c"),
            "-o",
            str(exe),
        ]
        L.check(L.run(cmd, f"allowcontrol:compile:{label}"), f"allowcontrol:compile:{label}")
        res = L.run([str(exe)], f"allowcontrol:run:{label}")
        if res.returncode == 0:
            raise SystemExit(f"allowcontrol:{label}: mutant unexpectedly passed test_dcn41_allow")
        print(f"allowcontrol: {label} caught (rc={res.returncode})")


def cmd_cxx():
    out_dir = L.BUILD / "cxx"
    out_dir.mkdir(parents=True, exist_ok=True)
    sources = _dcn41_c_sources()
    for src in sources:
        obj = out_dir / (src.stem + ".o")
        cmd = [
            L.CLANG,
            "-x",
            "c++",
            "-std=c++17",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fno-exceptions",
            "-fno-rtti",
            f"-I{L.SRC}",
            "-c",
            str(src),
            "-o",
            str(obj),
        ]
        L.check(L.run(cmd, f"cxx:{src.name}"), f"cxx:{src.name}")
    print(f"cxx: {len(sources)}/{len(sources)} files compiled cleanly as C++17")


def _kext_common_flags(mksdk):
    return [
        "-target",
        "x86_64-apple-macos11.0",
        "-mkernel",
        "-mno-sse",
        "-mno-sse2",
        "-mno-mmx",
        "-mno-3dnow",
        "-mno-avx",
        "-mno-x87",
        "-msoft-float",
        "-nostdinc",
        "-fno-builtin",
        "-fno-common",
        "-fno-stack-protector",
        "-Os",
        "-g",
        "-Wall",
        "-Werror",
        "-Wno-unused-command-line-argument",
        "-DKERNEL",
        "-DKERNEL_PRIVATE",
        "-DDRIVER_PRIVATE",
        "-DAPPLE",
        "-DNeXT",
        "-D_FORTIFY_SOURCE=0",
        "-isystem",
        str(mksdk / "Headers"),
        f"-I{L.SRC}",
    ]


def cmd_kextcheck():
    tools = discover_tools()
    mksdk = tools["mksdk"]
    if not (mksdk / "Headers").is_dir():
        raise SystemExit(f"kextcheck: missing MacKernelSDK Headers under {mksdk}")
    if not tools["objdump"]:
        raise SystemExit("kextcheck: llvm-objdump / objdump not found")

    out_dir = L.BUILD / "kextcheck"
    out_dir.mkdir(parents=True, exist_ok=True)

    sources = _dcn41_c_sources()
    common = _kext_common_flags(mksdk)
    c_objs = []
    cxx_objs = []

    for src in sources:
        c_obj = out_dir / f"{src.stem}_c.o"
        cxx_obj = out_dir / f"{src.stem}_cxx.o"

        L.check(
            L.run([tools["kext_cc"], "-std=c11", *common, "-c", str(src), "-o", str(c_obj)],
                  f"kextcheck:c:{src.name}"),
            f"kextcheck:c:{src.name}",
        )
        L.check(
            L.run(
                [
                    tools["kext_cc"],
                    "-x",
                    "c++",
                    "-std=c++17",
                    "-fapple-kext",
                    "-fno-exceptions",
                    "-fno-rtti",
                    "-fno-c++-static-destructors",
                    "-fcheck-new",
                    *common,
                    "-c",
                    str(src),
                    "-o",
                    str(cxx_obj),
                ],
                f"kextcheck:cxx:{src.name}",
            ),
            f"kextcheck:cxx:{src.name}",
        )
        c_objs.append(c_obj)
        cxx_objs.append(cxx_obj)

    for label, objs in (("c", c_objs), ("cxx", cxx_objs)):
        merged = out_dir / f"dcn41_{label}_merged.o"
        L.check(
            L.run([tools["ld"], "-r", "-arch", "x86_64", "-o", str(merged), *[str(o) for o in objs]],
                  f"kextcheck:ld:{label}"),
            f"kextcheck:ld:{label}",
        )
        nm_res = L.check(
            L.run([tools["nm"], "-u", str(merged)], f"kextcheck:nm:{label}"),
            f"kextcheck:nm:{label}",
        )
        undefs = [line for line in nm_res.stdout.splitlines() if line.strip()]
        if undefs:
            raise SystemExit(f"kextcheck:{label}: unexpected undefined symbols: {undefs}")

    all_objs = c_objs + cxx_objs
    fpu_script = L.HERE / "fpu_count.py"
    fpu_res = L.check(
        L.run([sys.executable, str(fpu_script), tools["objdump"], *[str(o) for o in all_objs]],
              "kextcheck:fpu_count"),
        "kextcheck:fpu_count",
    )
    fpu_total = int(fpu_res.stdout.strip())
    if fpu_total != 0:
        raise SystemExit(f"kextcheck: expected 0 FP/SIMD instructions, found {fpu_total}\n{fpu_res.stderr}")

    # Compile a small C11 translation unit including dcn41.h and dcn41_modes.h
    hdr_tu = out_dir / "hdr_probe.c"
    hdr_obj = out_dir / "hdr_probe.o"
    hdr_tu.write_text(
        '#include "dcn41.h"\n#include "dcn41_modes.h"\n'
        'unsigned dcn41_hdr_probe(void) { return (unsigned)DCN41_MODE_COUNT; }\n',
        encoding="utf-8",
    )
    L.check(
        L.run([tools["kext_cc"], "-std=c11", *common, "-c", str(hdr_tu), "-o", str(hdr_obj)],
              "kextcheck:hdr_probe"),
        "kextcheck:hdr_probe",
    )

    # 7-instruction FP/SIMD positive control
    pos_s = out_dir / "fpu_positive.s"
    pos_o = out_dir / "fpu_positive.o"
    pos_s.write_text(
        ".text\n"
        ".globl _fpu_pos_ctrl\n"
        "_fpu_pos_ctrl:\n"
        "  fld1\n"
        "  fnop\n"
        "  fstpl (%rsp)\n"
        "  movaps %xmm0, %xmm1\n"
        "  ldmxcsr (%rsp)\n"
        "  vzeroupper\n"
        "  emms\n"
        "  lfence\n"
        "  ret\n",
        encoding="utf-8",
    )
    L.check(
        L.run(
            [tools["kext_cc"], "-target", "x86_64-apple-macos11.0", "-c", str(pos_s), "-o", str(pos_o)],
            "kextcheck:fpu_pos_asm",
        ),
        "kextcheck:fpu_pos_asm",
    )
    pos_res = L.check(
        L.run([sys.executable, str(fpu_script), tools["objdump"], str(pos_o)],
              "kextcheck:fpu_pos_count"),
        "kextcheck:fpu_pos_count",
    )
    pos_count = int(pos_res.stdout.strip())
    if pos_count != 7:
        raise SystemExit(
            f"kextcheck: positive control expected 7 FP/SIMD insns, got {pos_count}\n{pos_res.stderr}"
        )

    lipo_res = L.check(
        L.run([tools["lipo"], "-info", str(out_dir / "dcn41_c_merged.o")], "kextcheck:lipo"),
        "kextcheck:lipo",
    )
    print(
        f"kextcheck: {len(all_objs)} objects, 0 undefined, 0 FP/SIMD, 7/7 positive control; "
        f"{lipo_res.stdout.strip()}"
    )


def cmd_guardcheck():
    pct = L.require_memory("guardcheck")
    try:
        L.run(["/bin/sh", "-c", "sleep 5"], "guardcheck:timeout", wall_s=0.2)
    except L.GuardKilled as exc:
        if exc.kind != "timeout":
            raise SystemExit(f"guardcheck: expected timeout guard, got {exc.kind}") from exc
    else:
        raise SystemExit("guardcheck: wall timeout did not trigger")
    print(f"guardcheck: memory OK ({pct:.1f}% free), timeout guard caught")


def main(argv):
    sub = argv[1] if len(argv) > 1 else "all"
    dispatch = {
        "regs": cmd_regs,
        "unit": cmd_unit,
        "allowcontrol": cmd_allowcontrol,
        "cxx": cmd_cxx,
        "kextcheck": cmd_kextcheck,
        "guardcheck": cmd_guardcheck,
    }
    if sub == "all":
        cmd_regs()
        cmd_unit()
        cmd_allowcontrol()
        cmd_cxx()
        cmd_kextcheck()
        return 0
    if sub not in dispatch:
        sys.stderr.write(f"usage: {argv[0]} [regs|unit|allowcontrol|cxx|kextcheck|guardcheck|all]\n")
        return 2
    dispatch[sub]()
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
