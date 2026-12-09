#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors
"""Count x87/MMX/SSE/AVX/FP instructions in x86_64 Mach-O objects or binaries."""

import re
import subprocess
import sys

sys.dont_write_bytecode = True

_DATA_IN_CODE_RE = re.compile(
    r"^\s*(0x[0-9a-fA-F]+|[0-9a-fA-F]+)\s+(0x[0-9a-fA-F]+|\d+)\s+\S+"
)
_INSN_RE = re.compile(
    r"^\s*([0-9a-fA-F]+):\s+([a-zA-Z0-9_.]+)(?:\s+(.*))?$"
)
_FP_MNEMONIC_RE = re.compile(
    r"^(?:f(?:2xm1|abs|add|bld|bstp|chs|clex|cmov|com|cos|decstp|div|free|"
    r"iadd|icom|idiv|ild|imul|incstp|init|ist|isub|ld|mul|nclex|ndisi|neni|"
    r"ninit|nop|nsave|nstcw|nstenv|nstsw|patan|prem|ptan|rndint|rstor|save|"
    r"scale|sin|sincos|sqrt|st|sub|tst|ucom|wait|xam|xch|xrstor|xsave|xtract|"
    r"yl2x)[a-z0-9]*|wait|vzeroall|vzeroupper|emms|femms|v?ldmxcsr|v?stmxcsr|"
    r"xsave[a-z0-9]*|xrstor[a-z0-9]*)$"
)
_FP_OPERAND_RE = re.compile(
    r"%(?:[xyz]mm\d+|mm[0-7]|k[0-7]|st(?:\([0-7]\))?)\b"
)
_REDZONE_RE = re.compile(r"-[0-9a-fx]+\(%rsp\)")


def parse_int(token):
    if token.startswith(("0x", "0X")):
        return int(token, 16)
    return int(token, 10)


def read_data_in_code(objdump, obj_path):
    """Return sorted [start, end) intervals from LC_DATA_IN_CODE entries."""
    proc = subprocess.run(
        [objdump, "--macho", "--data-in-code", obj_path],
        capture_output=True,
        text=True,
        check=False,
    )
    intervals = []
    if proc.returncode != 0:
        return intervals

    for raw in proc.stdout.splitlines():
        line = raw.strip()
        if not line or line.startswith(("offset", "Data in code", obj_path)):
            continue
        match = _DATA_IN_CODE_RE.match(line)
        if not match:
            continue
        start_tok, len_tok = match.group(1), match.group(2)
        try:
            start = int(start_tok, 16)
            length = parse_int(len_tok)
        except ValueError:
            continue
        if length > 0:
            intervals.append((start, start + length))
    return intervals


def in_intervals(addr, intervals):
    for lo, hi in intervals:
        if lo <= addr < hi:
            return True
    return False


def scan_object(objdump, obj_path, check_redzone=False):
    """Disassemble one Mach-O file and count non-data-in-code FP/SIMD insns."""
    dic_ranges = read_data_in_code(objdump, obj_path)
    proc = subprocess.run(
        [objdump, "-d", "--no-show-raw-insn", obj_path],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        sys.stderr.write(f"fpu_count: objdump failed on {obj_path}: {proc.stderr}\n")
        raise SystemExit(1)

    hits = 0
    rz_hits = []
    for line in proc.stdout.splitlines():
        match = _INSN_RE.match(line)
        if not match:
            continue
        addr = int(match.group(1), 16)
        mnemonic = match.group(2).lower()
        operands = (match.group(3) or "").lower()

        if check_redzone and _REDZONE_RE.search(operands) and not mnemonic.startswith("lea"):
            if not in_intervals(addr, dic_ranges):
                rz_hits.append(f"{obj_path}: 0x{addr:x}: {mnemonic} {operands}")

        if not (_FP_MNEMONIC_RE.match(mnemonic) or _FP_OPERAND_RE.search(operands)):
            continue

        if in_intervals(addr, dic_ranges):
            continue

        hits += 1
        sys.stderr.write(f"fpu_count: {obj_path}: 0x{addr:x}: {mnemonic} {operands}\n")

    if rz_hits:
        sys.stderr.write(f"FAIL: {len(rz_hits)} red-zone access(es):\n")
        for h in rz_hits[:20]:
            sys.stderr.write(f"  {h}\n")
        raise SystemExit(1)
    return hits


def main(argv):
    args = list(argv[1:])
    check_redzone = False
    if args and args[0] == "--fail-redzone":
        check_redzone = True
        args.pop(0)
    if len(args) < 2:
        sys.stderr.write(f"usage: {argv[0]} [--fail-redzone] <llvm-objdump> <obj.o> [...]\n")
        return 2

    objdump = args[0]
    total = 0
    for obj_path in args[1:]:
        total += scan_object(objdump, obj_path, check_redzone=check_redzone)

    print(total)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
