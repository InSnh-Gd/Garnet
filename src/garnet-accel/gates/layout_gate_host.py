#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
"""Host-twin vtable layout gate + negative controls over resolved KC images."""

from __future__ import annotations

import copy
import os
import struct
import subprocess
import sys

import common
import kextimg

# Synthetic kext load base disjoint from kernel collection virtual addresses.
KEXT_LOAD_BASE = 0xFFFFFF8080000000
SYNTH_FAM_BASE = 0xFFFFFF7F70000000


def _ensure_layout_path() -> None:
    if common.LAYOUT not in sys.path:
        sys.path.insert(0, common.LAYOUT)


def _load_kc_symbol_addrs() -> dict[str, int]:
    """Resolve defined exported symbol addresses across FAMILY, BOOT_KC, and SYS_KC."""
    _ensure_layout_path()
    import kcmod

    addrs: dict[str, int] = {}
    for path in (kcmod.FAMILY, kcmod.BOOT_KC, kcmod.SYS_KC):
        proc = subprocess.run(
            [kcmod.NM, "-gU", path],
            text=True,
            capture_output=True,
            check=True,
        )
        for line in proc.stdout.splitlines():
            parts = line.split(None, 2)
            if len(parts) != 3:
                continue
            addr_hex, _, sym_name = parts
            try:
                val = int(addr_hex, 16)
            except ValueError:
                continue
            if val != 0:
                addrs.setdefault(sym_name, val)
    return addrs


def _build_records(
    img: kextimg.KextImage,
    classes_map: dict,
    fwd_map: dict,
    kc_syms: dict[str, int],
) -> tuple[int, int, list[dict]]:
    ext_map, _ = img.build_reloc_maps()
    raw_lo, raw_hi = img.text_bounds()
    text_lo = KEXT_LOAD_BASE + raw_lo
    text_hi = KEXT_LOAD_BASE + raw_hi

    records: list[dict] = []
    for cls_idx, (leaf, parent, extra) in enumerate(common.LEAVES):
        vt_sym = common.ztv(leaf)
        if vt_sym not in img.by_name:
            raise RuntimeError(f"missing vtable symbol {vt_sym} in {img.path}")
        vt_va = img.by_name[vt_sym]
        pinfo = classes_map[parent]
        nslots = int(pinfo["nslots"])
        rows = pinfo["rows"]
        ovr = common.override_slots(leaf, parent, extra, classes_map, fwd_map)

        ours: list[int] = []
        fam: list[int] = []

        for idx in range(nslots):
            slot_va = vt_va + 16 + 8 * idx
            row = rows[idx]

            # Resolve family slot pointer.
            fam_addr = 0
            if not row.get("pure"):
                for msym in row.get("mangled", []):
                    if msym in kc_syms:
                        fam_addr = kc_syms[msym]
                        break
            if fam_addr == 0:
                raw_va = int(row.get("va", 0))
                fam_addr = raw_va if raw_va != 0 else (SYNTH_FAM_BASE + cls_idx * 0x10000 + idx * 0x10 + 0x10)
                if text_lo <= fam_addr < text_hi:
                    fam_addr = SYNTH_FAM_BASE + cls_idx * 0x10000 + idx * 0x10 + 0x10
            fam.append(fam_addr)

            # Resolve our kext slot pointer.
            if slot_va in ext_map:
                sym_name, addend = ext_map[slot_va]
                if sym_name not in kc_syms:
                    raise RuntimeError(
                        f"{leaf}[{idx}]: external reloc {sym_name} not found in KC symbol tables"
                    )
                ours.append(kc_syms[sym_name] + addend)
            else:
                local_va = img.u64(slot_va)
                ours.append(0 if local_va == 0 else KEXT_LOAD_BASE + local_va)

        # Trailing zero terminators.
        term_va = vt_va + 16 + 8 * nslots
        if term_va in ext_map:
            sym_name, addend = ext_map[term_va]
            ours_term = kc_syms.get(sym_name, 1) + addend
        else:
            raw_term = img.u64(term_va) if img.file_offset(term_va, 8) is not None else 1
            ours_term = 0 if raw_term == 0 else KEXT_LOAD_BASE + raw_term
        ours.append(ours_term)
        fam.append(0)

        records.append(
            {
                "leaf": leaf,
                "parent": parent,
                "nslots": nslots,
                "ovr": ovr,
                "ours": ours,
                "fam": fam,
            }
        )

    return text_lo, text_hi, records


def _pack_payload(text_lo: int, text_hi: int, records: list[dict]) -> bytes:
    chunks: list[bytes] = [struct.pack("<QQI", text_lo, text_hi, len(records))]
    for rec in records:
        name_b = rec["leaf"].encode("utf-8")
        chunks.append(struct.pack("<I", len(name_b)))
        chunks.append(name_b)
        chunks.append(struct.pack("<II", rec["nslots"], len(rec["ovr"])))
        if rec["ovr"]:
            chunks.append(struct.pack(f"<{len(rec['ovr'])}H", *rec["ovr"]))
        chunks.append(struct.pack(f"<{len(rec['ours'])}Q", *rec["ours"]))
        chunks.append(struct.pack(f"<{len(rec['fam'])}Q", *rec["fam"]))
    return b"".join(chunks)


def _run_host_bin(host_bin: str, payload: bytes) -> tuple[int, str]:
    proc = subprocess.run(
        [host_bin],
        input=payload,
        capture_output=True,
    )
    out = proc.stdout.decode("utf-8", errors="replace").strip()
    err = proc.stderr.decode("utf-8", errors="replace").strip()
    return proc.returncode, (out if out else err)


def _expect_fail(
    host_bin: str,
    text_lo: int,
    text_hi: int,
    records: list[dict],
    want_verdict: str,
    label: str,
) -> None:
    rc, out = _run_host_bin(host_bin, _pack_payload(text_lo, text_hi, records))
    if rc == 0 or want_verdict not in out:
        raise RuntimeError(
            f"negative control {label!r} failed: rc={rc}, expected {want_verdict!r}, got {out!r}"
        )


def _run_negative_controls(
    host_bin: str, text_lo: int, text_hi: int, base_records: list[dict]
) -> int:
    by_leaf = {r["leaf"]: r for r in base_records}
    checks = 0

    # 5 negative controls on NEGATIVE_CLASS (GarnetDisplayPipe).
    neg = by_leaf[common.NEGATIVE_CLASS]
    neg_ovr = set(neg["ovr"])
    inh_slot = next(i for i in range(neg["nslots"]) if i not in neg_ovr)
    ovr_slot = next(i for i in neg["ovr"] if i not in common.OSDEFINE_SLOTS)

    r1 = copy.deepcopy(neg)
    r1["ours"][inh_slot] ^= 0x100
    _expect_fail(host_bin, text_lo, text_hi, [r1], "SLOT_DIFFERS", "neg-slot-differs")
    checks += 1

    r2 = copy.deepcopy(neg)
    r2["ours"][ovr_slot] = text_hi + 0x1000
    _expect_fail(host_bin, text_lo, text_hi, [r2], "OVERRIDE_OUTSIDE", "neg-ovr-outside")
    checks += 1

    r3 = copy.deepcopy(neg)
    r3["fam"][ovr_slot] = r3["ours"][ovr_slot]
    _expect_fail(host_bin, text_lo, text_hi, [r3], "OVERRIDE_IS_FAMILY", "neg-ovr-is-family")
    checks += 1

    r4 = copy.deepcopy(neg)
    r4["ours"][r4["nslots"]] = text_lo + 0x10
    _expect_fail(host_bin, text_lo, text_hi, [r4], "NO_TERMINATOR", "neg-no-terminator")
    checks += 1

    r5 = copy.deepcopy(neg)
    r5["fam"][r5["nslots"]] = SYNTH_FAM_BASE + 0x9990
    _expect_fail(host_bin, text_lo, text_hi, [r5], "FAMILY_LONGER", "neg-family-longer")
    checks += 1

    # Exhaustive negative controls across GarnetFramebuffer slots 305..348 + length mutations.
    fb = by_leaf[common.FB_LEAF]
    fb_ovr = set(fb["ovr"])
    for slot in range(305, 349):
        if slot >= fb["nslots"]:
            break
        rf = copy.deepcopy(fb)
        if slot in fb_ovr:
            rf["ours"][slot] = text_hi + 0x2000
            _expect_fail(
                host_bin, text_lo, text_hi, [rf], "OVERRIDE_OUTSIDE", f"fb-ovr-outside-{slot}"
            )
            checks += 1
            rf2 = copy.deepcopy(fb)
            rf2["fam"][slot] = rf2["ours"][slot]
            _expect_fail(
                host_bin, text_lo, text_hi, [rf2], "OVERRIDE_IS_FAMILY", f"fb-ovr-is-fam-{slot}"
            )
            checks += 1
        else:
            rf["ours"][slot] ^= 0x200
            _expect_fail(
                host_bin, text_lo, text_hi, [rf], "SLOT_DIFFERS", f"fb-slot-differs-{slot}"
            )
            checks += 1

    fb_long = copy.deepcopy(fb)
    fb_long["fam"][fb_long["nslots"]] = SYNTH_FAM_BASE + 0x8880
    _expect_fail(host_bin, text_lo, text_hi, [fb_long], "FAMILY_LONGER", "fb-longer")
    checks += 1

    fb_short = copy.deepcopy(fb)
    fb_short["fam"][fb_short["nslots"] - 1] = 0
    _expect_fail(host_bin, text_lo, text_hi, [fb_short], "FAMILY_NULL", "fb-shorter")
    checks += 1

    return checks


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        sys.stderr.write("usage: layout_gate_host.py <GarnetAccel-macho> <layout_gate_host-bin>\n")
        return 2

    kext_path, host_bin = argv[1], argv[2]
    img = kextimg.KextImage(kext_path)
    classes_map = common.model()
    fwd_map = common.forwarded()
    kc_syms = _load_kc_symbol_addrs()

    text_lo, text_hi, records = _build_records(img, classes_map, fwd_map, kc_syms)
    rc, out = _run_host_bin(host_bin, _pack_payload(text_lo, text_hi, records))
    want_slots = common.expected_slots(classes_map)
    want_line = f"ALL MATCH: {common.EXPECT_CLASSES} classes, {want_slots} slots compared"
    if rc != 0 or out != want_line:
        sys.stderr.write(f"FAIL: layout_gate_host expected {want_line!r}, got rc={rc} {out!r}\n")
        return 1

    neg_count = _run_negative_controls(host_bin, text_lo, text_hi, records)
    print(f"{out} (+ {neg_count} negative controls PASS)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
