#!/usr/bin/env python3
"""Compile minimal test subclasses against IOAccelFamily2_decl.h and audit vtables and exports."""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys

import exports
import gen_header
import kcmod
import objvt

_HERE = os.path.dirname(os.path.abspath(__file__))


def _require_env(var_name: str) -> str:
    value = os.environ.get(var_name, "").strip()
    if not value:
        sys.exit(f"error: {var_name} must be set and non-empty")
    return os.path.expanduser(value)


def _resolve_sdk() -> str:
    value = os.environ.get("GARNET_SDK", "").strip()
    if value:
        return os.path.expanduser(value)
    try:
        proc = subprocess.run(
            ["xcrun", "--sdk", "macosx", "--show-sdk-path"],
            text=True,
            capture_output=True,
            check=True,
        )
    except (OSError, subprocess.CalledProcessError) as exc:
        sys.exit(f"error: GARNET_SDK unset and xcrun failed: {exc}")
    sdk = proc.stdout.strip()
    if not sdk:
        sys.exit("error: xcrun returned empty macOS SDK path")
    return sdk


MKSDK: str = _require_env("GARNET_MKSDK")
SDK: str = _resolve_sdk()

DEFAULT_CLASSES: frozenset[str] = frozenset(
    {
        "IOAccel2DContext2",
        "IOAccelCommandQueue",
        "IOAccelContext2",
        "IOAccelDisplayMachine",
        "IOAccelEventMachine2",
        "IOAccelEventMachineFast2",
        "IOAccelMemory",
        "IOAccelMemoryMap",
        "IOAccelResource2",
        "IOAccelSharedUserClient2",
        "IOAccelSubmitter2",
        "IOAccelSysMemory",
        "IOAccelTask",
        "IOAccelVidMemory",
        "IOAccelerator",
        "IOGraphicsAccelerator2",
    }
)

_SDK_BASES = frozenset({"OSObject", "IOService", "IOUserClient"})


def _ensure_layout(regen: bool) -> None:
    required = ("model.json", "slots.json", "IOAccelFamily2_decl.h")
    missing = any(not os.path.isfile(os.path.join(kcmod.OUT, name)) for name in required)
    if not regen and not missing:
        return
    for script in ("dump_vtables.py", "gen_header.py"):
        proc = subprocess.run(
            [sys.executable, os.path.join(_HERE, script)],
            stdout=subprocess.DEVNULL,
        )
        if proc.returncode != 0:
            sys.exit(proc.returncode)


def _lookup_visible_slot(slots_classes: dict, cls: str, idx: int) -> dict | None:
    cur = cls
    key = str(idx)
    while cur in slots_classes:
        entry = slots_classes[cur]["slots"].get(key)
        if entry is not None:
            return entry
        cur = slots_classes[cur]["super"]
    return None


def _emit_test_cpp(selected: list[str], model: dict, slots: dict, src_path: str) -> None:
    hdr_path = os.path.join(kcmod.OUT, "IOAccelFamily2_decl.h")
    lines = [f'#include "{hdr_path}"', ""]
    slots_classes = slots["classes"]

    for cls in selected:
        tcls = f"GarnetT_{cls}"
        csan = gen_header.san(cls)
        lines.append(f"class {tcls} : public {cls} {{")
        lines.append(f"    OSDeclareDefaultStructors({tcls})")
        lines.append("public:")
        for row in model["classes"][cls]["rows"]:
            if not row["pure"]:
                continue
            idx = row["i"]
            entry = _lookup_visible_slot(slots_classes, cls, idx)
            if entry is None:
                raise RuntimeError(f"missing slot metadata for pure {cls}[{idx}]")
            if entry["kind"] == "real":
                ret_macro = f"GARNET_R_{gen_header.san(entry['owner'])}_{idx}"
                lines.append(
                    f"    virtual {ret_macro} {entry['name']}"
                    f"({entry['args']}){entry['cv']} override {{ return 0; }}"
                )
            else:
                lines.append(f"    virtual void _vslot{idx}() override {{}}")
        lines.append("};")
        lines.append(f"OSDefineMetaClassAndStructors({tcls}, {cls})")
        lines.append(
            f'static_assert(sizeof({tcls}) == GARNET_{csan}_SIZE, "{tcls} size mismatch");'
        )
        lines.append("")

    os.makedirs(os.path.dirname(src_path), exist_ok=True)
    with open(src_path, "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines))


def _compile_test(src_path: str, obj_path: str) -> tuple[int, str]:
    cxx = os.environ.get("KEXT_CXX", "").strip() or os.environ.get("CXX", "").strip() or "clang++"
    cmd = [
        cxx,
        "-target",
        "x86_64-apple-macos11.0",
        "-arch",
        "x86_64",
        "-mmacosx-version-min=11.0",
        "-isysroot",
        SDK,
        "-nostdinc",
        f"-I{os.path.join(MKSDK, 'Headers')}",
        "-std=c++17",
        "-Os",
        "-mkernel",
        "-fapple-kext",
        "-fcheck-new",
        "-fno-builtin",
        "-fno-common",
        "-fno-stack-protector",
        "-fno-c++-static-destructors",
        "-fno-exceptions",
        "-fno-rtti",
        "-D_FORTIFY_SOURCE=0",
        "-DAPPLE",
        "-DNeXT",
        "-DDRIVER_PRIVATE",
        "-DKERNEL",
        "-DKERNEL_PRIVATE",
        "-Wno-inconsistent-missing-override",
        "-c",
        src_path,
        "-o",
        obj_path,
    ]
    proc = subprocess.run(cmd, text=True, capture_output=True)
    return (proc.returncode, (proc.stderr or proc.stdout).strip())


def _audit_object(
    selected: list[str],
    model: dict,
    slots: dict,
    forwarded: dict,
    obj_path: str,
) -> tuple[int, list[str]]:
    exp_table = exports.load()
    classes = model["classes"]
    slots_classes = slots["classes"]
    mismatches: list[str] = []
    total_slots = 0

    for cls in selected:
        tcls = f"GarnetT_{cls}"
        vt_sym = f"__ZTV{len(tcls)}{tcls}"
        vt = objvt.vtable(obj_path, vt_sym)
        if vt is None:
            mismatches.append(f"{cls}: missing vtable symbol {vt_sym}")
            continue

        while vt and vt[-1]["kind"] == "null":
            vt.pop()

        cinfo = classes[cls]
        if len(vt) != cinfo["nslots"]:
            mismatches.append(
                f"{cls}: compiled vtable has {len(vt)} slots, expected {cinfo['nslots']}"
            )
            continue

        total_slots += len(vt)
        def_syms = sorted({entry["sym"] for entry in vt if entry["kind"] == "def"})
        dem_map = dict(zip(def_syms, kcmod.demangle(def_syms)))

        sdk_base = next(anc for anc in cinfo["chain"] if anc in _SDK_BASES)
        sdk_rows = classes[sdk_base]["rows"]
        nsdk = len(sdk_rows)
        fwd_set = set(forwarded.get(cls, []))
        tprefix = f"{tcls}::"

        for idx, entry in enumerate(vt):
            row = cinfo["rows"][idx]
            kind = entry["kind"]
            sym = entry["sym"]

            if kind == "def":
                dem = dem_map[sym]
                stripped = dem[len(tprefix) :] if dem.startswith(tprefix) else dem
                if row["pure"]:
                    vis = _lookup_visible_slot(slots_classes, cls, idx)
                    if vis is None:
                        mismatches.append(f"{cls}[{idx}]: missing visible slot metadata")
                        continue
                    expected = (
                        f"{vis['name']}({vis['args']}){vis['cv']}"
                        if vis["kind"] == "real"
                        else f"_vslot{idx}()"
                    )
                    if stripped != expected:
                        mismatches.append(
                            f"{cls}[{idx}]: pure override {stripped!r} != {expected!r}"
                        )
                else:
                    sdk_name = sdk_rows[idx]["name"] if idx < nsdk else ""
                    sdk_tail = sdk_name.split("::", 1)[1] if "::" in sdk_name else sdk_name
                    ok_dtor = (
                        idx < nsdk
                        and stripped == f"~{tcls}()"
                        and sdk_tail.startswith("~")
                    )
                    ok_meta = (
                        idx < nsdk
                        and stripped == "getMetaClass() const"
                        and sdk_tail == "getMetaClass() const"
                    )
                    if not (ok_dtor or ok_meta):
                        mismatches.append(
                            f"{cls}[{idx}]: unexpected override {stripped!r} on non-pure slot"
                        )
            elif kind == "null":
                mismatches.append(f"{cls}[{idx}]: interior null slot")
            elif kind == "ref":
                if row["pure"]:
                    mismatches.append(f"{cls}[{idx}]: pure slot left unresolved ({sym})")
                elif sym in row["mangled"]:
                    if exports.exported_name([sym]) is None:
                        mismatches.append(
                            f"{cls}[{idx}]: referenced symbol {sym} is not exported"
                        )
                elif sym.startswith("__garnet_nonexported_") and sym.endswith(f"_{idx}"):
                    if idx not in fwd_set:
                        mismatches.append(
                            f"{cls}[{idx}]: non-exported slot {sym} missing from forwarded.json"
                        )
                else:
                    mismatches.append(
                        f"{cls}[{idx}]: ref {sym} does not match {row['mangled']}"
                    )

    # Link audit: every undefined symbol not exported must be quarantined as __garnet_nonexported_.
    proc = subprocess.run(
        [kcmod.NM, "-u", obj_path],
        text=True,
        capture_output=True,
        check=True,
    )
    for line in proc.stdout.splitlines():
        parts = line.split()
        if not parts:
            continue
        sym = parts[-1]
        if sym not in exp_table and not sym.startswith("__garnet_nonexported_"):
            mismatches.append(f"link: undefined unexported symbol {sym}")

    return (total_slots, mismatches)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--all", action="store_true", help="Check every emitted class")
    parser.add_argument(
        "--keep", action="store_true", help="Keep generated C++ source and object files"
    )
    parser.add_argument(
        "--only", help="Comma-separated list of emitted classes to verify"
    )
    parser.add_argument(
        "--regen", action="store_true", help="Regenerate model and header before verifying"
    )
    args = parser.parse_args(argv)

    _ensure_layout(args.regen)

    with open(os.path.join(kcmod.OUT, "model.json"), "r", encoding="utf-8") as fh:
        model = json.load(fh)
    with open(os.path.join(kcmod.OUT, "slots.json"), "r", encoding="utf-8") as fh:
        slots = json.load(fh)
    with open(os.path.join(kcmod.OUT, "forwarded.json"), "r", encoding="utf-8") as fh:
        forwarded = json.load(fh)

    order: list[str] = slots["order"]
    if args.only:
        wanted = {item.strip() for item in args.only.split(",") if item.strip()}
        selected = [cls for cls in order if cls in wanted]
    elif args.all:
        selected = list(order)
    else:
        selected = [cls for cls in order if cls in DEFAULT_CLASSES]

    build_dir = os.path.join(kcmod.OUT, "build")
    src_path = os.path.join(build_dir, "check_layout_test.cpp")
    obj_path = os.path.join(build_dir, "check_layout_test.o")

    try:
        _emit_test_cpp(selected, model, slots, src_path)
        rc, diag = _compile_test(src_path, obj_path)
        if rc != 0:
            print("COMPILE FAILED")
            for line in diag.splitlines()[:15]:
                print(line)
            return 2

        total_slots, mismatches = _audit_object(selected, model, slots, forwarded, obj_path)
        if not mismatches:
            print(f"MATCH: {len(selected)} classes, {total_slots} slots verified")
            return 0

        print(f"MISMATCH: {len(mismatches)} issue(s) across {len(selected)} classes")
        for item in mismatches[:20]:
            print(f"  - {item}")
        return 1
    finally:
        if not args.keep:
            for path in (src_path, obj_path):
                try:
                    os.unlink(path)
                except OSError:
                    pass
            try:
                os.rmdir(build_dir)
            except OSError:
                pass


if __name__ == "__main__":
    raise SystemExit(main())
