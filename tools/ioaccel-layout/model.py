#!/usr/bin/env python3
"""Decode x86_64 kernel collection vtables, OSMetaClass metadata, and class hierarchies."""

from __future__ import annotations

import json
import struct
import sys
from typing import Iterable

import kcmod

_VTABLE_PREFIX = "__ZTV"
_DEMANGLED_VTABLE_PREFIX = "vtable for "
_STRICT_TERM_IMAGES = frozenset({"IOAcceleratorFamily2", "AppleParavirtGPU"})


def _decode_chained_ptr(word: int) -> tuple[int | None, int]:
    """Decode a DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE 64-bit pointer word."""
    if word == 0:
        return (None, 0)
    if word & (1 << 63):
        return (0, word)
    level = (word >> 30) & 0x3
    offset = word & 0x3FFFFFFF
    va = (kcmod.KERNEL_BASE + offset) if level == 0 else offset
    return (level, va)


def _vtable_symbol(cls: str) -> str:
    return f"{_VTABLE_PREFIX}{len(cls)}{cls}"


def _discover_classes(images: Iterable[kcmod.Image]) -> list[str]:
    raw_pairs: list[tuple[str, str]] = []
    for img in images:
        syms = [sym for addr, sym in img.syms if addr != 0 and sym.startswith(_VTABLE_PREFIX)]
        demangled = kcmod.demangle(syms)
        for dem in demangled:
            if not dem.startswith(_DEMANGLED_VTABLE_PREFIX):
                continue
            cls = dem[len(_DEMANGLED_VTABLE_PREFIX) :]
            if not cls or "::" in cls or " " in cls:
                continue
            raw_pairs.append((cls, img.name))

    raw_pairs.sort()
    discovered: list[str] = []
    seen: set[str] = set()
    for cls, _ in raw_pairs:
        if cls not in seen:
            seen.add(cls)
            discovered.append(cls)
    return discovered


def _decode_metaclass(
    cls: str,
    images: list[kcmod.Image],
    boot_kc: kcmod.Image,
    sys_kc: kcmod.Image,
) -> dict[str, object]:
    """Extract (ctor, size, super) from the x86_64 OSMetaClass constructor."""
    candidates = (
        f"__ZN{len(cls)}{cls}9MetaClassC2Ev",
        f"__ZN{len(cls)}{cls}9MetaClassC1Ev",
    )
    found_img: kcmod.Image | None = None
    found_sym: str | None = None
    for sym in candidates:
        for img in images:
            if sym in img.by_name:
                found_img = img
                found_sym = sym
                break
        if found_img is not None:
            break

    if found_img is None or found_sym is None:
        return {"ctor": None, "size": None, "super": None}

    va = found_img.by_name[found_sym]
    code = found_img.rdbytes(va, 96)
    if code is None:
        return {"ctor": found_sym, "size": None, "super": None}

    # Locate `leaq disp32(%rip), %rsi` (48 8d 35) loading className, followed by REX.W or xor.
    pos: int | None = None
    for idx in range(len(code) - 7):
        if code[idx : idx + 3] != b"\x48\x8d\x35":
            continue
        disp = struct.unpack_from("<i", code, idx + 3)[0]
        text = found_img.cstr(va + idx + 7 + disp)
        if text and text.isidentifier() and code[idx + 7] in (0x48, 0x31):
            pos = idx + 7
            break

    if pos is None:
        return {"ctor": found_sym, "size": None, "super": None}

    sup_lvl: int | None = None
    sup_va: int | None = None
    super_name: str | None = None

    if pos + 7 <= len(code) and code[pos : pos + 3] == b"\x48\x8b\x15":
        disp = struct.unpack_from("<i", code, pos + 3)[0]
        word = found_img.rd64(va + pos + 7 + disp)
        if word is not None:
            sup_lvl, sup_va = _decode_chained_ptr(word)
        pos += 7
    elif pos + 7 <= len(code) and code[pos : pos + 3] == b"\x48\x8d\x15":
        disp = struct.unpack_from("<i", code, pos + 3)[0]
        sup_va = va + pos + 7 + disp
        sup_lvl = 0 if found_img.name == "BootKC" else 1
        pos += 7
    elif pos + 2 <= len(code) and code[pos : pos + 2] == b"\x31\xd2":
        super_name = None
        pos += 2

    inst_size: int | None = None
    if pos + 5 <= len(code) and code[pos] == 0xB9:
        inst_size = struct.unpack_from("<I", code, pos + 1)[0]

    if sup_lvl is not None and sup_va is not None:
        target_img = boot_kc if sup_lvl == 0 else sys_kc
        meta_syms = [
            sym for sym in target_img.aliases_at(sup_va) if sym.endswith("10gMetaClassE")
        ]
        if meta_syms:
            dem = kcmod.demangle([meta_syms[0]])[0]
            super_name = dem.removesuffix("::gMetaClass")
        else:
            super_name = f"?0x{sup_va:x}"

    return {"ctor": found_sym, "size": inst_size, "super": super_name}


def _decode_vtable(
    cls: str,
    images: list[kcmod.Image],
    boot_kc: kcmod.Image,
    sys_kc: kcmod.Image,
    pure_va: int,
) -> dict[str, object] | None:
    vt_sym = _vtable_symbol(cls)
    img: kcmod.Image | None = None
    for cand in images:
        if vt_sym in cand.by_name:
            img = cand
            break
    if img is None:
        return None

    start = img.by_name[vt_sym]
    end = img.vtable_end(vt_sym)
    cap = (end - start - 16) // 8
    words: list[int] = []
    for i in range(cap):
        word = img.rd64(start + 16 + 8 * i)
        if word is None:
            raise ValueError(f"out-of-bounds vtable word at {cls}[{i}]")
        words.append(word)

    first_zero = next((i for i, w in enumerate(words) if w == 0), cap)
    if img.name in _STRICT_TERM_IMAGES:
        if any(w != 0 for w in words[first_zero:]):
            raise ValueError(
                f"non-zero word after vtable terminator in {img.name}::{cls}"
            )

    rows: list[dict[str, object]] = []
    for i in range(first_zero):
        raw = words[i]
        lvl, va = _decode_chained_ptr(raw)
        is_pure = lvl == 0 and va == pure_va
        if lvl is None:
            mangled: list[str] = []
        else:
            target_img = boot_kc if lvl == 0 else sys_kc
            mangled = target_img.aliases_at(va)
        rows.append(
            {
                "i": i,
                "off": 16 + 8 * i,
                "raw": raw,
                "lvl": lvl,
                "va": va,
                "pure": is_pure,
                "mangled": mangled,
                "name": "",
                "aliases": [],
                "intro": cls,
                "kind": "new",
            }
        )

    return {
        "image": img.name,
        "vt_sym": vt_sym,
        "nslots": first_zero,
        "nterm": cap - first_zero,
        "rows": rows,
    }


def build(extra: Iterable[str] = ()) -> dict[str, object]:
    """Build the complete inheritance and vtable model from local KC images."""
    fam = kcmod.Image(kcmod.FAMILY, "IOAcceleratorFamily2")
    pv = kcmod.Image(kcmod.PARAVIRT, "AppleParavirtGPU")
    sys_kc = kcmod.Image(kcmod.SYS_KC, "SystemKC")
    boot_kc = kcmod.Image(kcmod.BOOT_KC, "BootKC")
    images = [fam, pv, sys_kc, boot_kc]
    pure_va = boot_kc.by_name["___cxa_pure_virtual"]

    meta_cache: dict[str, dict[str, object]] = {}

    def get_meta(cls: str) -> dict[str, object]:
        if cls not in meta_cache:
            meta_cache[cls] = _decode_metaclass(cls, images, boot_kc, sys_kc)
        return meta_cache[cls]

    def build_chain(cls: str) -> list[str]:
        chain = [cls]
        cur = cls
        while cur != "OSMetaClassBase":
            # OSObject registers NULL runtime superclass but inherits OSMetaClassBase in C++.
            nxt = "OSMetaClassBase" if cur == "OSObject" else get_meta(cur)["super"]
            if not isinstance(nxt, str) or not nxt or nxt.startswith("?") or nxt in chain:
                break
            chain.append(nxt)
            cur = nxt
        return chain

    seeds = _discover_classes((fam, pv))
    all_classes: set[str] = set(seeds) | set(extra)
    chains: dict[str, list[str]] = {}
    queue = sorted(all_classes)
    while queue:
        cls = queue.pop()
        if cls in chains:
            continue
        chain = build_chain(cls)
        chains[cls] = chain
        for anc in chain:
            if anc not in all_classes:
                all_classes.add(anc)
                queue.append(anc)

    classes: dict[str, dict[str, object]] = {}
    to_demangle: set[str] = set()
    for cls in sorted(all_classes):
        vt = _decode_vtable(cls, images, boot_kc, sys_kc, pure_va)
        if vt is None:
            continue
        meta = get_meta(cls)
        for row in vt["rows"]:
            to_demangle.update(row["mangled"])
        classes[cls] = {
            "chain": chains[cls],
            "ctor": meta["ctor"],
            "image": vt["image"],
            "nslots": vt["nslots"],
            "nterm": vt["nterm"],
            "rows": vt["rows"],
            "size": meta["size"],
            "super": meta["super"],
            "vt_sym": vt["vt_sym"],
        }

    unique_mangled = sorted(to_demangle)
    demangled_map = dict(zip(unique_mangled, kcmod.demangle(unique_mangled)))

    for cls, info in classes.items():
        chain = info["chain"]
        parent = chain[1] if len(chain) > 1 and chain[1] in classes else None
        prows = classes[parent]["rows"] if parent is not None else None

        for row in info["rows"]:
            idx = row["i"]
            if row["lvl"] is None:
                row["name"] = "<null>"
                row["aliases"] = []
            elif row["pure"]:
                row["name"] = "__cxa_pure_virtual"
                row["aliases"] = []
            elif not row["mangled"]:
                row["name"] = f"<no symbol @0x{row['va']:x}>"
                row["aliases"] = []
            else:
                mangled = row["mangled"]
                row["name"] = demangled_map[mangled[0]]
                row["aliases"] = [demangled_map[m] for m in mangled[1:]]

            intro = cls
            for anc in chain[1:]:
                anc_info = classes.get(anc)
                if anc_info is not None and anc_info["nslots"] > idx:
                    intro = anc
            row["intro"] = intro

            if prows is None or idx >= len(prows):
                row["kind"] = "new"
            elif (row["va"], row["lvl"]) == (prows[idx]["va"], prows[idx]["lvl"]):
                row["kind"] = "inherit"
            else:
                row["kind"] = "override"

    return {"pure_va": pure_va, "classes": classes}


def main() -> None:
    if len(sys.argv) != 2:
        sys.exit("usage: model.py <output.json>")
    out_path = sys.argv[1]
    data = build()
    with open(out_path, "w", encoding="utf-8") as fh:
        fh.write(json.dumps(data, indent=0, sort_keys=True))


if __name__ == "__main__":
    main()
