#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors
"""Decode `REG <abs> <val> <us> <group/name>` census output using dcn_4_1_0_sh_mask.h."""

import argparse
from pathlib import Path
import re
import sys

sys.dont_write_bytecode = True

import dcn41lib as L

_REG_LINE_RE = re.compile(
    r"^\s*REG\s+(0x[0-9a-fA-F]+|\d+)\s+(0x[0-9a-fA-F]+|\d+)\s+(\S+)\s+(\S+)"
)
_MASK_RE = re.compile(r"^#define\s+([A-Za-z0-9_]+)__([A-Za-z0-9_]+)_MASK\s+(0x[0-9a-fA-F]+L?)\b")
_SHIFT_RE = re.compile(r"^#define\s+([A-Za-z0-9_]+)__([A-Za-z0-9_]+)__SHIFT\s+(0x[0-9a-fA-F]+|\d+)\b")


def load_fields(shmask_path):
    masks = {}
    shifts = {}
    with open(shmask_path, "r", encoding="utf-8") as fh:
        for line in fh:
            m = _MASK_RE.match(line)
            if m:
                masks.setdefault(m.group(1), {})[m.group(2)] = int(m.group(3).rstrip("Ll"), 16)
                continue
            m = _SHIFT_RE.match(line)
            if m:
                shifts.setdefault(m.group(1), {})[m.group(2)] = int(m.group(3), 0)

    by_reg = {}
    for reg, fld_masks in masks.items():
        fld_shifts = shifts.get(reg, {})
        entries = []
        for fld, mask in fld_masks.items():
            if fld in fld_shifts:
                entries.append((fld_shifts[fld], fld, mask))
        entries.sort()
        by_reg[reg] = entries
    return by_reg


def decode_stream(stream, fields_by_reg, only_re=None, nonzero_only=False):
    for raw in stream:
        m = _REG_LINE_RE.match(raw)
        if not m:
            continue
        addr = int(m.group(1), 0)
        val = int(m.group(2), 0)
        us = m.group(3)
        tag = m.group(4)

        if only_re and not only_re.search(tag):
            continue
        if nonzero_only and val == 0:
            continue

        reg_name = tag.split("/", 1)[-1]
        fields = fields_by_reg.get(reg_name, [])
        parts = []
        for shift, fld, mask in fields:
            fval = (val & mask) >> shift
            if nonzero_only and fval == 0:
                continue
            parts.append(f"{fld}=0x{fval:x}")
        decoded = " ".join(parts)
        if decoded:
            print(f"0x{addr:08x} = 0x{val:08x} ({us}us) {tag}: {decoded}")
        else:
            print(f"0x{addr:08x} = 0x{val:08x} ({us}us) {tag}")


def main(argv):
    parser = argparse.ArgumentParser(description="Decode garnettest regs census lines.")
    parser.add_argument("input", nargs="?", help="Census output file (default: stdin)")
    parser.add_argument("--shmask", default=str(L.SHMASK_H), help="Path to dcn_4_1_0_sh_mask.h")
    parser.add_argument("--only", default=None, help="Regex filter on <group/name>")
    parser.add_argument("--nonzero", action="store_true", help="Show only nonzero registers and fields")
    args = parser.parse_args(argv[1:])

    shmask_path = Path(args.shmask)
    fields = load_fields(shmask_path) if shmask_path.is_file() else {}
    only_re = re.compile(args.only) if args.only else None

    if args.input:
        with open(args.input, "r", encoding="utf-8") as fh:
            decode_stream(fh, fields, only_re=only_re, nonzero_only=args.nonzero)
    else:
        decode_stream(sys.stdin, fields, only_re=only_re, nonzero_only=args.nonzero)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
