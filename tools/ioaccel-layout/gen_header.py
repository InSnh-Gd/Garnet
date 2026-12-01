#!/usr/bin/env python3
"""Generate IOAccelFamily2 C++ declarations, slot metadata, and forwarder macros."""

from __future__ import annotations

import json
import os
import re
import sys

import dump_vtables
import exports
import kcmod

SDK_BASES: dict[str, str] = {
    "OSObject": "libkern/c++/OSObject.h",
    "IOService": "IOKit/IOService.h",
    "IOUserClient": "IOKit/IOUserClient.h",
}

EXTRA_SDK: dict[str, str] = {
    "IOFramebuffer": "IOKit/graphics/IOFramebuffer.h",
}

_SDK_VIRTUAL_SPECS: tuple[tuple[str, str, tuple[str, ...], str], ...] = (
    ("int", "getRetainCount", (), " const"),
    ("void", "retain", (), " const"),
    ("void", "release", (), " const"),
    ("void", "free", (), ""),
    ("IOReturn", "setProperties", ("OSObject *",), ""),
    ("bool", "attach", ("IOService *",), ""),
    ("bool", "start", ("IOService *",), ""),
    ("void", "stop", ("IOService *",), ""),
    ("bool", "terminate", ("IOOptionBits",), ""),
    ("bool", "finalize", ("IOOptionBits",), ""),
    ("bool", "requestTerminate", ("IOService *", "IOOptionBits"), ""),
    ("bool", "didTerminate", ("IOService *", "IOOptionBits", "bool *"), ""),
    ("IOWorkLoop *", "getWorkLoop", (), " const"),
    ("IOReturn", "requestProbe", ("IOOptionBits",), ""),
    ("IOReturn", "message", ("UInt32", "IOService *", "void *"), ""),
    ("IOReturn", "newUserClient", ("task_t", "void *", "UInt32", "IOUserClient **"), ""),
    (
        "IOReturn",
        "configureReport",
        ("IOReportChannelList *", "IOReportConfigureAction", "void *", "void *"),
        "",
    ),
    (
        "IOReturn",
        "updateReport",
        ("IOReportChannelList *", "IOReportConfigureAction", "void *", "void *"),
        "",
    ),
    (
        "IOReturn",
        "externalMethod",
        (
            "uint32_t",
            "IOExternalMethodArguments *",
            "IOExternalMethodDispatch *",
            "OSObject *",
            "void *",
        ),
        "",
    ),
    ("IOReturn", "clientClose", (), ""),
    ("IOReturn", "connectClient", ("IOUserClient *",), ""),
    (
        "IOReturn",
        "clientMemoryForType",
        ("UInt32", "IOOptionBits *", "IOMemoryDescriptor **"),
        "",
    ),
    ("IOExternalMethod *", "getTargetAndMethodForIndex", ("IOService **", "UInt32"), ""),
)

_TYPEDEF_EXPANSIONS: tuple[tuple[re.Pattern[str], str], ...] = (
    (re.compile(r"\buint32_t\b"), "unsigned int"),
    (re.compile(r"\bUInt32\b"), "unsigned int"),
    (re.compile(r"\bIOOptionBits\b"), "unsigned int"),
    (re.compile(r"\bIOReportConfigureAction\b"), "unsigned int"),
    (re.compile(r"\btask_t\b"), "task*"),
)

_BUILTIN_WORDS = frozenset(
    {
        "bool",
        "char",
        "const",
        "double",
        "float",
        "int",
        "long",
        "short",
        "signed",
        "unsigned",
        "void",
        "volatile",
    }
)

_PARAM_RE = re.compile(
    r"^(?:(?:const|volatile)\s+)*"
    r"(?:(?:signed|unsigned)\s+)?"
    r"(?:long\s+long|bool|char|double|float|int|long|short|void|[A-Za-z_]\w*)"
    r"(?:\s+(?:const|volatile))*"
    r"(?:\s*\*+(?:\s*const)?)*"
    r"(?:\s*&)?$"
)

_IDENT_RE = re.compile(r"[A-Za-z_]\w*")
_DECL_HEAD_RE = re.compile(r"^(.*?)([A-Za-z_~]\w*)$")


def san(name: str) -> str:
    """Replace every non-word character with an underscore for C macro identifiers."""
    return re.sub(r"\W", "_", name)


def split_args(arg_str: str) -> list[str]:
    """Split a C++ parameter list on top-level commas outside (), <>, and []."""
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


def _format_sdk_decl(ret: str, method: str, params: tuple[str, ...], cv: str) -> str:
    sep = "" if ret.endswith("*") else " "
    return f"{ret}{sep}{method}({', '.join(params)}){cv}"


def _sdk_demangled_tail(method: str, params: tuple[str, ...], cv: str) -> str:
    norm_params: list[str] = []
    for param in params:
        text = param
        for pattern, repl in _TYPEDEF_EXPANSIONS:
            text = pattern.sub(repl, text)
        text = re.sub(r"\s+\*", "*", text)
        norm_params.append(text)
    return f"{method}({', '.join(norm_params)}){cv}"


def _resolve_sdk_tables(classes: dict) -> tuple[set[int], dict[int, str]]:
    expected: dict[str, str] = {}
    for ret, method, params, cv in _SDK_VIRTUAL_SPECS:
        tail = _sdk_demangled_tail(method, params, cv)
        expected[tail] = _format_sdk_decl(ret, method, params, cv)

    skip: set[int] = set()
    overrides: dict[int, str] = {}
    matched_tails: set[str] = set()

    for row in classes["IOUserClient"]["rows"]:
        idx = row["i"]
        name = row["name"]
        tail = name.split("::", 1)[1] if "::" in name else name
        if tail.startswith("~") or tail == "getMetaClass() const":
            skip.add(idx)
        if tail in expected:
            overrides[idx] = expected[tail]
            matched_tails.add(tail)

    missing = sorted(set(expected) - matched_tails)
    if missing:
        raise RuntimeError(f"missing SDK virtuals in IOUserClient: {', '.join(missing)}")
    return skip, overrides


def _check_params(arg_str: str) -> tuple[bool, set[str], set[str], str]:
    """Validate ABI safety of parameter types and return (ok, fwd_classes, fwd_enums, reason)."""
    fwd_classes: set[str] = set()
    fwd_enums: set[str] = set()
    for param in split_args(arg_str):
        if not param or param == "void":
            continue
        if param == "...":
            return (False, set(), set(), "variadic parameter")
        if not _PARAM_RE.match(param):
            return (False, set(), set(), f"unsupported parameter syntax: {param}")
        user_types = [tok for tok in _IDENT_RE.findall(param) if tok not in _BUILTIN_WORDS]
        if not user_types:
            continue
        by_value = "*" not in param and "&" not in param
        if by_value:
            for typ in user_types:
                if len(typ) >= 2 and typ[0] == "e" and "A" <= typ[1] <= "Z":
                    fwd_enums.add(typ)
                else:
                    return (False, set(), set(), f"by-value user type: {typ}")
        else:
            fwd_classes.update(user_types)
    return (True, fwd_classes, fwd_enums, "")


def _topo_order(classes: dict) -> tuple[set[str], list[str]]:
    emit = {
        cls
        for cls, info in classes.items()
        if info["size"]
        and info["super"]
        and (info["image"] == "IOAcceleratorFamily2" or cls == "IOAccelerator")
    }
    order: list[str] = []
    seen: set[str] = set()

    def visit(cls: str) -> None:
        if cls in seen:
            return
        seen.add(cls)
        sup = classes[cls]["super"]
        if sup in emit:
            visit(sup)
        order.append(cls)

    for cls in sorted(emit):
        visit(cls)

    for cls in order:
        sup = classes[cls]["super"]
        if sup not in emit and sup not in SDK_BASES:
            raise RuntimeError(f"unsupported superclass {sup!r} for emitted class {cls!r}")
    return emit, order


def _paravirt_override_slots(model: dict, order: list[str]) -> dict[str, set[int]]:
    classes = model["classes"]
    result: dict[str, set[int]] = {}
    for cls in order:
        crows = classes[cls]["rows"]
        overridden: set[int] = set()
        for desc in dump_vtables.descendants(model, cls):
            if classes[desc]["image"] != "AppleParavirtGPU":
                continue
            drows = classes[desc]["rows"]
            limit = min(len(crows), len(drows))
            for i in range(limit):
                if (drows[i]["va"], drows[i]["lvl"]) != (crows[i]["va"], crows[i]["lvl"]):
                    overridden.add(i)
        result[cls] = overridden
    return result


def _slot_label(cls: str, idx: int, row: dict) -> str:
    exported = exports.exported_name(row["mangled"])
    if exported is not None:
        return exported
    return f"__garnet_nonexported_{san(cls)}_{idx}"


def _format_forward_def(cls: str, idx: int, decl_text: str) -> str:
    head, tail = decl_text.split("(", 1)
    match = _DECL_HEAD_RE.match(head)
    if not match:
        raise RuntimeError(f"cannot parse forwarder declaration: {decl_text!r}")
    ret_prefix, method_name = match.group(1), match.group(2)
    vt_sym = f"__ZTV{len(cls)}{cls}"
    byte_off = 16 + 8 * idx
    asm_body = (
        f"movq {vt_sym}@GOTPCREL(%rip), %rax\\n\\t"
        f"movq {byte_off}(%rax), %rax\\n\\t"
        f"jmpq *%rax"
    )
    return (
        f'__attribute__((naked)) {ret_prefix}Leaf::{method_name}({tail} '
        f'{{ __asm__("{asm_body}"); }}'
    )


def generate(out_dir: str) -> None:
    model_path = os.path.join(out_dir, "model.json")
    with open(model_path, "r", encoding="utf-8") as fh:
        model = json.load(fh)
    classes = model["classes"]

    emit, order = _topo_order(classes)
    sdk_skip, sdk_overrides = _resolve_sdk_tables(classes)
    pv_over = _paravirt_override_slots(model, order)

    class_vis: dict[str, dict[int, dict]] = {}
    class_sigs: dict[str, set[tuple[str, str, str]]] = {}
    class_decls: dict[str, list[str]] = {}
    class_new_counts: dict[str, int] = {}
    slots_classes: dict[str, dict] = {}
    all_fwd_classes: set[str] = set()
    all_fwd_enums: set[str] = set()
    downgraded: list[str] = []
    unhandled_sdk: list[str] = []

    for cls in order:
        info = classes[cls]
        parent = info["super"]
        pinfo = classes[parent]
        pn = pinfo["nslots"]
        psz = pinfo["size"]
        prows = pinfo["rows"]

        sdk_base = next(anc for anc in info["chain"] if anc in SDK_BASES)
        nsdk = classes[sdk_base]["nslots"]

        vis = dict(class_vis.get(parent, {}))
        sigs = set(class_sigs.get(parent, set()))
        my_slots: dict[int, dict] = {}
        decls: list[str] = []
        new_count = 0

        for row in info["rows"]:
            idx = row["i"]
            is_new = idx >= pn
            parent_pure = (not is_new) and prows[idx]["pure"]
            concrete_over_pure = parent_pure and (not row["pure"])
            changed_target = (not is_new) and (
                (row["va"], row["lvl"]) != (prows[idx]["va"], prows[idx]["lvl"])
            )

            if idx < nsdk and changed_target and idx not in sdk_skip:
                if idx not in sdk_overrides:
                    unhandled_sdk.append(f"{cls}[{idx}] {row['name']}")
                    continue
                label = _slot_label(cls, idx, row)
                sdk_decl = sdk_overrides[idx]
                decls.append(f'    virtual {sdk_decl} override __asm__("{label}");')
                entry = {
                    "kind": "sdk",
                    "name": sdk_decl,
                    "args": "",
                    "cv": "",
                    "pure": False,
                    "new": False,
                    "owner": cls,
                    "label": label,
                }
                my_slots[idx] = entry
                vis[idx] = entry
            elif is_new or (row["pure"] and idx not in vis):
                want_real = row["pure"] or parent_pure or (idx in pv_over[cls])
                chosen_sig: dict | None = None
                if want_real:
                    cand = dump_vtables.slot_signature(model, cls, idx)
                    if cand is None:
                        downgraded.append(f"{cls}\t{idx}\tno concrete signature")
                    else:
                        ok, f_cls, f_enum, reason = _check_params(cand["args"])
                        if not ok:
                            downgraded.append(
                                f"{cls}\t{idx}\t{cand['name']}({cand['args']}){cand['cv']}\t{reason}"
                            )
                        else:
                            sig_key = (cand["name"], cand["args"], cand["cv"])
                            if sig_key in sigs:
                                downgraded.append(
                                    f"{cls}\t{idx}\t{cand['name']}({cand['args']}){cand['cv']}\toverload collision"
                                )
                            else:
                                chosen_sig = cand
                                sigs.add(sig_key)
                                all_fwd_classes.update(f_cls)
                                all_fwd_enums.update(f_enum)

                label = _slot_label(cls, idx, row)
                asm_part = "" if row["pure"] else f' __asm__("{label}")'
                pure_part = " = 0" if row["pure"] else ""

                if chosen_sig is not None:
                    ret_macro = f"GARNET_R_{san(cls)}_{idx}"
                    decls.append(
                        f"    virtual {ret_macro} {chosen_sig['name']}"
                        f"({chosen_sig['args']}){chosen_sig['cv']}{asm_part}{pure_part};"
                    )
                    entry = {
                        "kind": "real",
                        "name": chosen_sig["name"],
                        "args": chosen_sig["args"],
                        "cv": chosen_sig["cv"],
                        "pure": bool(row["pure"]),
                        "new": is_new,
                        "owner": cls,
                        "label": label,
                    }
                else:
                    placeholder = f"_vslot{idx}"
                    decls.append(f"    virtual void {placeholder}(){asm_part}{pure_part};")
                    entry = {
                        "kind": "placeholder",
                        "name": placeholder,
                        "args": "",
                        "cv": "",
                        "pure": bool(row["pure"]),
                        "new": is_new,
                        "owner": cls,
                        "label": label,
                    }

                my_slots[idx] = entry
                vis[idx] = entry
                if is_new:
                    new_count += 1
            elif concrete_over_pure and idx in vis:
                label = _slot_label(cls, idx, row)
                entry = dict(vis[idx])
                entry["pure"] = False
                entry["new"] = False
                entry["label"] = label
                if entry["kind"] == "real":
                    ret_macro = f"GARNET_R_{san(entry['owner'])}_{idx}"
                    decls.append(
                        f"    virtual {ret_macro} {entry['name']}"
                        f'({entry["args"]}){entry["cv"]} override __asm__("{label}");'
                    )
                else:
                    decls.append(
                        f'    virtual void _vslot{idx}() override __asm__("{label}");'
                    )
                my_slots[idx] = entry
                vis[idx] = entry
            elif (not is_new) and (not concrete_over_pure):
                if changed_target and idx >= nsdk and (not row["pure"]) and idx in vis:
                    label = _slot_label(cls, idx, row)
                    entry = dict(vis[idx])
                    entry["pure"] = False
                    entry["new"] = False
                    entry["label"] = label
                    if entry["kind"] == "real":
                        ret_macro = f"GARNET_R_{san(entry['owner'])}_{idx}"
                        decls.append(
                            f"    virtual {ret_macro} {entry['name']}"
                            f'({entry["args"]}){entry["cv"]} override __asm__("{label}");'
                        )
                    else:
                        decls.append(
                            f'    virtual void _vslot{idx}() override __asm__("{label}");'
                        )
                    my_slots[idx] = entry
                    vis[idx] = entry

        class_vis[cls] = vis
        class_sigs[cls] = sigs
        class_decls[cls] = decls
        class_new_counts[cls] = new_count
        slots_classes[cls] = {
            "nslots": info["nslots"],
            "parent_nslots": pn,
            "parent_size": psz,
            "size": info["size"],
            "super": parent,
            "slots": my_slots,
        }

    # Build forwarder declarations and naked tail-jump macros.
    forwarded: dict[str, list[int]] = {}
    fwd_macro_lines: list[str] = []
    for cls in order:
        info = classes[cls]
        sdk_base = next(anc for anc in info["chain"] if anc in SDK_BASES)
        nsdk = classes[sdk_base]["nslots"]
        vis = class_vis[cls]

        items: list[tuple[int, str]] = []
        for row in info["rows"]:
            idx = row["i"]
            if row["pure"] or idx in sdk_skip:
                continue
            if exports.exported_name(row["mangled"]) is not None:
                continue
            if idx < nsdk:
                if idx not in sdk_overrides:
                    unhandled_sdk.append(f"fwd:{cls}[{idx}] {row['name']}")
                    continue
                decl_text = sdk_overrides[idx]
            else:
                entry = vis.get(idx)
                if entry is None:
                    continue
                if entry["kind"] == "real":
                    ret_macro = f"GARNET_R_{san(entry['owner'])}_{idx}"
                    decl_text = f"{ret_macro} {entry['name']}({entry['args']}){entry['cv']}"
                else:
                    decl_text = f"void _vslot{idx}()"
            items.append((idx, decl_text))

        if not items:
            continue
        forwarded[cls] = [idx for idx, _ in items]
        csan = san(cls)

        decl_macro = [f"#define GARNET_FWD_DECLS_{csan} \\"]
        for pos, (_, decl_text) in enumerate(items):
            cont = " \\" if pos + 1 < len(items) else ""
            decl_macro.append(f"    virtual {decl_text} override;{cont}")
        fwd_macro_lines.extend(decl_macro)
        fwd_macro_lines.append("")

        def_macro = [f"#define GARNET_FWD_DEFS_{csan}(Leaf) \\"]
        for pos, (idx, decl_text) in enumerate(items):
            cont = " \\" if pos + 1 < len(items) else ""
            def_macro.append(f"    {_format_forward_def(cls, idx, decl_text)}{cont}")
        fwd_macro_lines.extend(def_macro)
        fwd_macro_lines.append("")

    # Assemble IOAccelFamily2_decl.h.
    hdr: list[str] = [
        "/* Auto-generated IOAcceleratorFamily2 layout declarations. Local build artifact. */",
        "#ifndef GARNET_IOACCELFAMILY2_DECL_H",
        "#define GARNET_IOACCELFAMILY2_DECL_H",
        "",
        "#include <stdint.h>",
        "#include <IOKit/IOService.h>",
        "#include <IOKit/IOUserClient.h>",
        "#include <libkern/c++/OSObject.h>",
        "#include <IOKit/graphics/IOFramebuffer.h>",
        "",
        "#pragma clang diagnostic push",
        '#pragma clang diagnostic ignored "-Wmismatched-tags"',
        '#pragma clang diagnostic ignored "-Woverloaded-virtual"',
        "",
    ]

    for sdk_cls in [*sorted(SDK_BASES), *sorted(EXTRA_SDK)]:
        sinfo = classes[sdk_cls]
        sc = san(sdk_cls)
        hdr.append(f"#define GARNET_{sc}_SIZE 0x{sinfo['size']:x}u")
        hdr.append(f"#define GARNET_{sc}_NSLOTS {sinfo['nslots']}")
        hdr.append(
            f'static_assert(sizeof({sdk_cls}) == GARNET_{sc}_SIZE, "{sdk_cls} size mismatch");'
        )
    hdr.append("")

    for enum_name in sorted(all_fwd_enums):
        hdr.append(f"enum {enum_name} : unsigned int;")
    ext_classes = sorted(
        typ
        for typ in all_fwd_classes
        if typ not in emit and typ not in all_fwd_enums and typ not in SDK_BASES
    )
    for ext_name in ext_classes:
        hdr.append(f"class {ext_name};")
    for cls in order:
        hdr.append(f"class {cls};")
    hdr.append("")

    for cls in order:
        csan = san(cls)
        for idx, entry in sorted(slots_classes[cls]["slots"].items()):
            if entry["kind"] == "real":
                macro = f"GARNET_R_{csan}_{idx}"
                hdr.append(f"#ifndef {macro}")
                hdr.append(f"#define {macro} uint64_t")
                hdr.append("#endif")
    hdr.append("")

    for cls in order:
        info = classes[cls]
        parent = info["super"]
        sz = info["size"]
        psz = classes[parent]["size"]
        pad = sz - psz
        if pad < 0 or (pad % 8) != 0:
            raise RuntimeError(
                f"invalid padding delta {pad} for {cls} (size={sz}, parent {parent}={psz})"
            )
        csan = san(cls)
        psan = san(parent)
        hdr.append(f"#define GARNET_{csan}_SIZE 0x{sz:x}u")
        hdr.append(f"#define GARNET_{csan}_NSLOTS {info['nslots']}")
        hdr.append(f"class {cls} : public {parent} {{")
        hdr.append(f"    OSDeclareAbstractStructors({cls})")
        hdr.append("public:")
        hdr.extend(class_decls[cls])
        if pad > 0:
            hdr.append("private:")
            hdr.append(f"    alignas(8) uint8_t _garnet_pad_{csan}[0x{pad:x}];")
        hdr.append("};")
        hdr.append(
            f'static_assert(sizeof({cls}) == GARNET_{csan}_SIZE, "{cls} instance size mismatch");'
        )
        hdr.append(
            f"static_assert(GARNET_{csan}_NSLOTS == GARNET_{psan}_NSLOTS + "
            f'{class_new_counts[cls]}, "{cls} slot count mismatch");'
        )
        hdr.append("")

    hdr.extend(fwd_macro_lines)
    hdr.append("#pragma clang diagnostic pop")
    hdr.append("#endif")

    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "downgraded.txt"), "w", encoding="utf-8") as fh:
        fh.write("\n".join(downgraded) + ("\n" if downgraded else ""))

    with open(os.path.join(out_dir, "forwarded.json"), "w", encoding="utf-8") as fh:
        fh.write(json.dumps(forwarded, indent=1, sort_keys=True))

    with open(os.path.join(out_dir, "slots.json"), "w", encoding="utf-8") as fh:
        fh.write(
            json.dumps({"order": order, "classes": slots_classes}, indent=0, sort_keys=True)
        )

    with open(os.path.join(out_dir, "IOAccelFamily2_decl.h"), "w", encoding="utf-8") as fh:
        fh.write("\n".join(hdr) + "\n")

    if unhandled_sdk:
        for item in unhandled_sdk:
            print(f"warning: unhandled SDK slot: {item}", file=sys.stderr)


def main() -> None:
    generate(kcmod.OUT)


if __name__ == "__main__":
    main()
