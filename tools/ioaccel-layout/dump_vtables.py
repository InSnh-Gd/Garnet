#!/usr/bin/env python3
"""Dump vtable model, per-class TSV tables, paravirt overrides, and Markdown summary."""

from __future__ import annotations

import json
import os
import re

import kcmod
import model as kc_model

_SIG_RE = re.compile(r"^([A-Za-z_]\w*)::([A-Za-z_~]\w*)\((.*)\)( const)?$")

_VTABLE_COLUMNS = (
    "idx",
    "byte_off(from vtable symbol)",
    "target(lvl:va)",
    "pure",
    "introduced_by",
    "kind",
    "demangled",
    "mangled",
    "aliases",
)


def sig_of(demangled: str) -> dict[str, str | None] | None:
    """Parse an unqualified C++ member signature <Class>::<method>(<args>)[ const]."""
    match = _SIG_RE.match(demangled)
    if not match:
        return None
    return {
        "cls": match.group(1),
        "name": match.group(2),
        "args": match.group(3),
        "cv": match.group(4) or "",
    }


def descendants(model: dict, cls: str) -> list[str]:
    """Return strict subclasses of cls prioritizing AppleParavirtGPU, shorter chains, then name."""
    classes = model["classes"]
    subs = [
        name
        for name, info in classes.items()
        if name != cls and cls in info["chain"]
    ]
    subs.sort(
        key=lambda name: (
            classes[name]["image"] != "AppleParavirtGPU",
            len(classes[name]["chain"]),
            name,
        )
    )
    return subs


def slot_signature(model: dict, cls: str, i: int) -> dict | None:
    """Resolve the best concrete signature for slot i of cls or its descendants."""
    classes = model["classes"]
    candidates = [cls, *descendants(model, cls)]
    for cand in candidates:
        info = classes[cand]
        if i >= info["nslots"]:
            continue
        row = info["rows"][i]
        if row["pure"]:
            continue
        parsed = sig_of(row["name"])
        if parsed is not None and parsed["cls"] in info["chain"]:
            return {
                "cls": parsed["cls"],
                "name": parsed["name"],
                "args": parsed["args"],
                "cv": parsed["cv"],
                "from": cand,
            }
    return None


def _write_vtable_tsvs(model: dict, out_dir: str) -> None:
    vt_dir = os.path.join(out_dir, "vtables")
    os.makedirs(vt_dir, exist_ok=True)
    header_cols = "# columns: " + "\t".join(_VTABLE_COLUMNS)

    for cls in sorted(model["classes"]):
        info = model["classes"][cls]
        sz_text = hex(info["size"]) if info["size"] else "?"
        chain_text = ">".join(info["chain"])
        meta_line = (
            f"# {cls} image={info['image']} vtable={info['vt_sym']} "
            f"nslots={info['nslots']} (+{info['nterm']} terminator) "
            f"size={sz_text} super={info['super']} chain={chain_text}"
        )
        lines = [meta_line, header_cols]
        for row in info["rows"]:
            target = "-" if row["lvl"] is None else f"{row['lvl']}:0x{row['va']:x}"
            pure_col = "PURE" if row["pure"] else ""
            lines.append(
                "\t".join(
                    (
                        str(row["i"]),
                        f"0x{row['off']:x}",
                        target,
                        pure_col,
                        row["intro"],
                        row["kind"],
                        row["name"],
                        ",".join(row["mangled"]),
                        " | ".join(row["aliases"]),
                    )
                )
            )
        path = os.path.join(vt_dir, f"{cls}.tsv")
        with open(path, "w", encoding="utf-8") as fh:
            fh.write("\n".join(lines) + "\n")


def _write_paravirt_overrides(model: dict, out_dir: str) -> None:
    lines = ["paravirt_class\tparent\tslot\tbyte_off\tintroduced_by\tdemangled"]
    for cls in sorted(model["classes"]):
        info = model["classes"][cls]
        if info["image"] != "AppleParavirtGPU":
            continue
        for row in info["rows"]:
            if row["kind"] not in ("override", "new"):
                continue
            lines.append(
                "\t".join(
                    (
                        cls,
                        str(info["super"]),
                        str(row["i"]),
                        f"0x{row['off']:x}",
                        row["intro"],
                        row["name"],
                    )
                )
            )
    path = os.path.join(out_dir, "paravirt_overrides.tsv")
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines) + "\n")


def _write_summary(model: dict, out_dir: str) -> None:
    classes = model["classes"]
    lines = [
        "# IOAcceleratorFamily2 Vtable Summary",
        "",
        "Generated from local x86_64 kernel collection images.",
        "",
        "## All classes",
        "",
        "| class | image | slots | size | super | new | overrides | inherited | pure |",
        "| --- | --- | --- | --- | --- | --- | --- | --- | --- |",
    ]

    for cls in sorted(classes):
        info = classes[cls]
        rows = info["rows"]
        n_new = sum(1 for r in rows if r["kind"] == "new")
        n_ovr = sum(1 for r in rows if r["kind"] == "override")
        n_inh = sum(1 for r in rows if r["kind"] == "inherit")
        n_pure = sum(1 for r in rows if r["pure"])
        sz_text = hex(info["size"]) if info["size"] else "?"
        sup_text = info["super"] if info["super"] else "-"
        lines.append(
            f"| {cls} | {info['image']} | {info['nslots']} | {sz_text} | "
            f"{sup_text} | {n_new} | {n_ovr} | {n_inh} | {n_pure} |"
        )

    lines.extend(["", "## Pure virtuals", ""])
    for cls in sorted(classes):
        info = classes[cls]
        pure_rows = [r for r in info["rows"] if r["pure"]]
        if not pure_rows:
            continue
        lines.extend(
            [
                f"### {cls} ({len(pure_rows)} pure of {info['nslots']} slots)",
                "",
                "| slot | byte off | signature (from) |",
                "| --- | --- | --- |",
            ]
        )
        for row in pure_rows:
            sig = slot_signature(model, cls, row["i"])
            if sig is not None:
                desc = f"`{sig['name']}({sig['args']}){sig['cv']}` ({sig['from']})"
            else:
                desc = "no implementing descendant found"
            lines.append(f"| {row['i']} | 0x{row['off']:x} | {desc} |")
        lines.append("")

    path = os.path.join(out_dir, "summary.md")
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines).rstrip() + "\n")


def main() -> None:
    os.makedirs(kcmod.OUT, exist_ok=True)
    data = kc_model.build()

    model_path = os.path.join(kcmod.OUT, "model.json")
    with open(model_path, "w", encoding="utf-8") as fh:
        fh.write(json.dumps(data, indent=0, sort_keys=True))

    _write_vtable_tsvs(data, kcmod.OUT)
    _write_paravirt_overrides(data, kcmod.OUT)
    _write_summary(data, kcmod.OUT)


if __name__ == "__main__":
    main()
