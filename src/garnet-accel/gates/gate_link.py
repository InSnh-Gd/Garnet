#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
"""Build-time Gates A (vtable slots), B (KC exports), and C (layout freshness)."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile

import common
import kextimg

LAYOUT: str = common.LAYOUT


def _ensure_layout_import_path() -> None:
    if LAYOUT not in sys.path:
        sys.path.insert(0, LAYOUT)


def gate_a(img: kextimg.KextImage, classes_map: dict, fwd_map: dict) -> tuple[int, list[str]]:
    """Verify every vtable slot and terminator for all 15 managed leaf classes."""
    problems: list[str] = []
    ext_map, _ = img.build_reloc_maps()
    text_lo, text_hi = img.text_bounds()

    total_slots = 0
    seen_classes = 0

    for leaf, parent, extra in common.LEAVES:
        vt_sym = common.ztv(leaf)
        if vt_sym not in img.by_name:
            problems.append(f"gate A: {leaf}: missing vtable symbol {vt_sym}")
            continue

        seen_classes += 1
        vt_va = img.by_name[vt_sym]
        if img.u64(vt_va) != 0 or img.u64(vt_va + 8) != 0:
            problems.append(f"gate A: {leaf}: non-zero Itanium vtable header")
            continue

        pinfo = classes_map[parent]
        nslots = int(pinfo["nslots"])
        rows = pinfo["rows"]
        ovr = set(common.override_slots(leaf, parent, extra, classes_map, fwd_map))

        for idx in range(nslots):
            slot_va = vt_va + 16 + 8 * idx
            row = rows[idx]
            if idx in ovr:
                if slot_va in ext_map:
                    sym_name, _ = ext_map[slot_va]
                    problems.append(
                        f"gate A: {leaf}[{idx}]: expected local override, got external reloc {sym_name}"
                    )
                    continue
                target = img.u64(slot_va)
                if not (text_lo <= target < text_hi):
                    problems.append(
                        f"gate A: {leaf}[{idx}]: override target 0x{target:x} outside __TEXT [0x{text_lo:x}, 0x{text_hi:x})"
                    )
            else:
                if slot_va not in ext_map:
                    target = img.u64(slot_va)
                    sym = img.name_at(target) or f"0x{target:x}"
                    problems.append(
                        f"gate A: {leaf}[{idx}]: expected inherited slot ({row['name']}), got local {sym}"
                    )
                    continue
                sym_name, addend = ext_map[slot_va]
                if addend != 0:
                    problems.append(
                        f"gate A: {leaf}[{idx}]: non-zero addend 0x{addend:x} on {sym_name}"
                    )
                elif sym_name not in row["mangled"]:
                    problems.append(
                        f"gate A: {leaf}[{idx}]: inherited reloc {sym_name} not in {row['mangled']}"
                    )

        term_va = vt_va + 16 + 8 * nslots
        term_val = img.u64(term_va) if img.file_offset(term_va, 8) is not None else -1
        if term_va in ext_map or term_val != 0:
            problems.append(
                f"gate A: {leaf}: missing zero terminator at slot {nslots} (val=0x{term_val:x})"
            )

        total_slots += nslots

    want_slots = common.expected_slots(classes_map)
    if seen_classes != common.EXPECT_CLASSES:
        problems.append(
            f"gate A: checked {seen_classes} classes, expected {common.EXPECT_CLASSES}"
        )
    if total_slots != want_slots:
        problems.append(f"gate A: checked {total_slots} slots, expected {want_slots}")
    return total_slots, problems


def gate_b(img: kextimg.KextImage) -> list[str]:
    """Verify every undefined import exists in the exported KC symbol tables."""
    _ensure_layout_import_path()
    import exports

    exp_table = exports.load()
    problems: list[str] = []
    for sym in img.undef_syms():
        if sym not in exp_table:
            problems.append(f"gate B: unresolved import {sym} absent from KC exports")
    return problems


def gate_c() -> list[str]:
    """Verify IOAccelFamily2_decl.h is fresh (in a scratch dir) and check_layout.py matches."""
    live_out = common.LAYOUT_OUT
    live_hdr = os.path.join(live_out, "IOAccelFamily2_decl.h")
    live_model = os.path.join(live_out, "model.json")

    if not os.path.isfile(live_hdr):
        return [f"gate C: missing live header {live_hdr} (STALE)"]
    if not os.path.isfile(live_model):
        return [f"gate C: missing model.json {live_model}"]

    with tempfile.TemporaryDirectory(prefix="garnet-gate-c-") as tmp_dir:
        shutil.copy2(live_model, os.path.join(tmp_dir, "model.json"))
        env_regen = dict(os.environ, GARNET_LAYOUT_OUT=tmp_dir)
        regen_proc = subprocess.run(
            [sys.executable, os.path.join(LAYOUT, "gen_header.py")],
            env=env_regen,
            text=True,
            capture_output=True,
        )
        if regen_proc.returncode != 0:
            detail = (regen_proc.stderr or regen_proc.stdout).strip()
            return [f"gate C: gen_header.py failed (rc={regen_proc.returncode}): {detail}"]

        regen_hdr = os.path.join(tmp_dir, "IOAccelFamily2_decl.h")
        if not os.path.isfile(regen_hdr):
            return ["gate C: gen_header.py failed: did not emit IOAccelFamily2_decl.h"]

        with open(live_hdr, "rb") as fh_live, open(regen_hdr, "rb") as fh_new:
            if fh_live.read() != fh_new.read():
                return [
                    "gate C: IOAccelFamily2_decl.h is STALE relative to model.json / gen_header.py"
                ]

    env_check = dict(os.environ, GARNET_LAYOUT_OUT=live_out)
    chk_proc = subprocess.run(
        [sys.executable, os.path.join(LAYOUT, "check_layout.py")],
        env=env_check,
        text=True,
        capture_output=True,
    )
    if chk_proc.returncode != 0:
        detail = (chk_proc.stderr or chk_proc.stdout).strip()
        return [f"gate C: check_layout.py did not MATCH (rc={chk_proc.returncode}): {detail}"]

    return []


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        sys.stderr.write("usage: gate_link.py <GarnetAccel-macho>\n")
        return 2

    img = kextimg.KextImage(argv[1])
    classes_map = common.model()
    fwd_map = common.forwarded()

    total_slots, prob_a = gate_a(img, classes_map, fwd_map)
    prob_b = gate_b(img)
    prob_c = gate_c()

    problems = prob_a + prob_b + prob_c
    if problems:
        for p in problems[:40]:
            sys.stderr.write(f"FAIL: {p}\n")
        return 1

    print(
        f"GATES A/B/C PASS: {common.EXPECT_CLASSES} classes, {total_slots} slots, "
        f"{len(img.undef_syms())} imports verified"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
