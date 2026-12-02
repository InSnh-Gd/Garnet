#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
"""Generate garnet_tramp.inc with hook trampolines and naked GOT forwarders."""

from __future__ import annotations

import json
import os
import re
import sys

import common

_DECL_HEAD_RE = re.compile(r"^(.*?)([A-Za-z_~]\w*)$")


def slots_json() -> dict:
    """Return slots.json['classes'] from the active layout output directory."""
    with open(os.path.join(common.LAYOUT_OUT, "slots.json"), "r", encoding="utf-8") as fh:
        return json.load(fh)["classes"]


def _san(name: str) -> str:
    return re.sub(r"\W", "_", name)


def _split_args(arg_str: str) -> list[str]:
    items: list[str] = []
    depth = 0
    buf: list[str] = []
    for ch in arg_str:
        if ch in "(<[":
            depth += 1
            buf.append(ch)
        elif ch in ")>]":
            if depth > 0:
                depth -= 1
            buf.append(ch)
        elif ch == "," and depth == 0:
            part = "".join(buf).strip()
            if part:
                items.append(part)
            buf = []
        else:
            buf.append(ch)
    tail = "".join(buf).strip()
    if tail:
        items.append(tail)
    return items


def _lookup_slot(slots_classes: dict, parent: str, idx: int) -> dict:
    cur = parent
    key = str(idx)
    while cur in slots_classes:
        entry = slots_classes[cur]["slots"].get(key)
        if entry is not None:
            return entry
        cur = slots_classes[cur]["super"]
    raise RuntimeError(f"missing slot metadata for {parent}[{idx}]")


def _parse_slot_sig(entry: dict, idx: int) -> tuple[str, str, list[str], str]:
    """Return (ret_type, method_name, arg_types, cv_qual)."""
    kind = entry["kind"]
    if kind == "real":
        ret_type = f"GARNET_R_{_san(entry['owner'])}_{idx}"
        method_name = entry["name"]
        arg_types = _split_args(entry["args"])
        cv_qual = entry["cv"]
        return ret_type, method_name, arg_types, cv_qual
    if kind == "sdk":
        full = entry["name"]
        paren = full.index("(")
        rparen = full.rindex(")")
        head = full[:paren].strip()
        arg_str = full[paren + 1 : rparen].strip()
        cv_qual = full[rparen + 1 :]
        match = _DECL_HEAD_RE.match(head)
        if not match:
            raise RuntimeError(f"cannot parse SDK signature: {full!r}")
        ret_type = match.group(1).strip()
        method_name = match.group(2)
        arg_types = _split_args(arg_str)
        return ret_type, method_name, arg_types, cv_qual
    return "void", f"_vslot{idx}", [], ""


def _named_params(arg_types: list[str]) -> list[tuple[str, str]]:
    out: list[tuple[str, str]] = []
    for i, typ in enumerate(arg_types):
        if typ == "void":
            continue
        out.append((typ, f"_a{i}"))
    return out


def _widen_expr(typ: str, name: str) -> str:
    if typ.rstrip().endswith("&"):
        return f"static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&{name}))"
    if "*" in typ:
        return f"static_cast<uint64_t>(reinterpret_cast<uintptr_t>({name}))"
    return f"static_cast<uint64_t>({name})"


def _emit_tramp_def(
    parent: str,
    cls_id: str,
    channel: str,
    idx: int,
    fallback: str,
    entry: dict,
) -> str:
    ret_type, method_name, arg_types, cv_qual = _parse_slot_sig(entry, idx)
    params = _named_params(arg_types)
    if len(params) > 6:
        raise RuntimeError(f"{parent}[{idx}] has {len(params)} args (> 6)")

    param_decl = ", ".join(f"{t} {n}" for t, n in params)
    is_void = ret_type == "void"
    hook_fn = "garnet_disphook_dispatch" if channel == "disp" else "garnet_vhook_dispatch"

    if params:
        widen_vals = ", ".join(_widen_expr(t, n) for t, n in params)
        args_init = f"uint64_t _args[{len(params)}] = {{ {widen_vals} }}; "
        args_ptr = "_args"
    else:
        args_init = ""
        args_ptr = "nullptr"

    if fallback == "base":
        this_ty = "const void *" if "const" in cv_qual else "void *"
        fn_args = ", ".join([this_ty] + [t for t, _ in params])
        call_args = ", ".join(["this"] + [n for _, n in params])
        fb_code = (
            f"using _BaseFn = {ret_type}(*)({fn_args}); "
            f"auto _fn = reinterpret_cast<_BaseFn>(garnet_ztvfam_{parent}[2u + {idx}u]); "
            + (f"_fn({call_args});" if is_void else f"return _fn({call_args});")
        )
    elif fallback == "zero":
        fb_code = "return;" if is_void else f"return garnet_from_u64<{ret_type}>(0u);"
    else:
        fb_code = "return;" if is_void else f"return garnet_from_u64<{ret_type}>({fallback});"

    hit_ret = "return;" if is_void else f"return garnet_from_u64<{ret_type}>(_rv);"
    self_expr = "const_cast<Leaf *>(this)" if "const" in cv_qual else "this"

    return (
        f"{ret_type} Leaf::{method_name}({param_decl}){cv_qual} {{ "
        f"if (garnet_aux_killed()) {{ {fb_code} }} "
        f"{args_init}uint64_t _rv = 0u; "
        f"if ({hook_fn}({cls_id}, {idx}u, {self_expr}, {args_ptr}, {len(params)}u, &_rv)) {{ {hit_ret} }} "
        f"{fb_code} }}"
    )


def _emit_naked_fwd(parent: str, idx: int, entry: dict) -> str:
    ret_type, method_name, arg_types, cv_qual = _parse_slot_sig(entry, idx)
    param_decl = ", ".join(t for t in arg_types if t != "void")
    vt_sym = common.ztv(parent)
    byte_off = 16 + 8 * idx
    asm_body = (
        f"movq {vt_sym}@GOTPCREL(%rip), %rax\\n\\t"
        f"movq {byte_off}(%rax), %rax\\n\\t"
        f"jmpq *%rax"
    )
    return (
        f'__attribute__((naked)) {ret_type} Leaf::{method_name}({param_decl}){cv_qual} '
        f'{{ __asm__("{asm_body}"); }}'
    )


def _emit_decl(idx: int, entry: dict) -> str:
    ret_type, method_name, arg_types, cv_qual = _parse_slot_sig(entry, idx)
    param_decl = ", ".join(t for t in arg_types if t != "void")
    return f"virtual {ret_type} {method_name}({param_decl}){cv_qual} override;"


def generate_text() -> str:
    slots_classes = slots_json()
    fwd_map = common.forwarded()
    parent_by_leaf = {leaf: parent for leaf, parent, _ in common.LEAVES}

    lines: list[str] = [
        "// Auto-generated by gates/gen_tramp.py. Do not edit.",
        "",
    ]

    for leaf, (cls_id, slot_modes, channel) in common.TRAMP.items():
        parent = parent_by_leaf[leaf]
        hand_set = set(common.HAND.get(leaf, []))
        tramp_set = set(slot_modes.keys())
        unhooked_fwd = [
            int(s)
            for s in fwd_map.get(parent, [])
            if int(s) not in tramp_set and int(s) not in hand_set
        ]

        decl_items: list[str] = []
        def_items: list[str] = []

        for idx in sorted(tramp_set):
            entry = _lookup_slot(slots_classes, parent, idx)
            decl_items.append(_emit_decl(idx, entry))
            def_items.append(_emit_tramp_def(parent, cls_id, channel, idx, slot_modes[idx], entry))

        for idx in sorted(unhooked_fwd):
            entry = _lookup_slot(slots_classes, parent, idx)
            decl_items.append(_emit_decl(idx, entry))
            def_items.append(_emit_naked_fwd(parent, idx, entry))

        lines.append(f"#define GARNET_TR_DECLS_{leaf} \\")
        for pos, item in enumerate(decl_items):
            cont = " \\" if pos + 1 < len(decl_items) else ""
            lines.append(f"    {item}{cont}")
        lines.append("")

        lines.append(f"#define GARNET_TR_DEFS_{leaf}(Leaf) \\")
        for pos, item in enumerate(def_items):
            cont = " \\" if pos + 1 < len(def_items) else ""
            lines.append(f"    {item}{cont}")
        lines.append("")

    return "\n".join(lines)


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        sys.stderr.write("usage: gen_tramp.py <output.inc>\n")
        return 2
    out_path = argv[1]
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", encoding="utf-8") as fh:
        fh.write(generate_text())
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
