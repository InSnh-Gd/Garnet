#!/usr/bin/env python3
"""Compare the native wire ABI and pure gm2vrt runtime headers used by Garnet."""

import argparse
import os
from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[2]
METAL = ROOT / "src/garnet-metal"


def code(path):
    return re.sub(r"/\*.*?\*/|//[^\n]*", " ", path.read_text(encoding="utf-8"), flags=re.S)


def tokens(text):
    return tuple(re.findall(r"\w+|[^\w\s]", text))


def compare(label, left, right):
    for key in sorted(left.keys() | right.keys()):
        if left.get(key) != right.get(key):
            raise ValueError(f"{label} {key} mismatch: {left.get(key)} != {right.get(key)}")


def check_mesa(header):
    def abi(path):
        text = code(path)
        definitions = {name: tokens(value) for name, value in
                       re.findall(r"^#define[ \t]+(\w+)[ \t]+([^\n]+)", text, re.M)}
        macros = {name: value for name, value in definitions.items()
                  if re.fullmatch(r"(?:GARNET_NATIVE_ABI_(?:VERSION|MINOR)|"
                                  r"RDNA4N_(?:ABI_(?:VERSION|MINOR)|CAP_\w+|"
                                  r"MEM_\w+|VRAM_PRESSURE_\w+|SEQNO_\w+|"
                                  r"SHADOW_\w+|TIMELINE_\w+|CS_TL_\w+|UMQ_\w+|"
                                  r"HW_IP_VCN_UNIFIED|SEQ_RING_VCN|VIDEO_\w+|"
                                  r"INFO_(?:READY|DISPLAY_ACTIVE|KILL_SWITCH)))", name)}
        selectors = dict(re.findall(r"^\s*(RDNA4N_SEL_\w+)\s*=\s*([^,}\n]+)", text, re.M))
        selectors.pop("RDNA4N_SEL_COUNT_1_12", None)
        structs = {
            name: tokens(body + suffix)
            for name, body, suffix in re.findall(r"\bstruct\s+(rdna4n_\w+)\s*\{([^{}]+)\}([^;]*);", text)
        }
        info_size_match = re.search(
            r"RDNA4N_STATIC_ASSERT\s*\(\s*sizeof\s*\(\s*struct\s+rdna4n_info\s*\)\s*==\s*(\d+)u?\s*,",
            text,
        )
        if not info_size_match or int(info_size_match[1]) != 224:
            got = info_size_match[1] if info_size_match else "missing"
            raise ValueError(f"{path}: sizeof(struct rdna4n_info) assert must be 224 (found {got})")
        abi = {**macros, **{key: tokens(value) for key, value in selectors.items()}, **structs}
        abi["rdna4n_info_size"] = (info_size_match[1],)
        abi["packing"] = tokens(" ".join(re.findall(r"^\s*#\s*pragma\s+pack[^\n]*", text, re.M)))
        pending = list(abi.values())
        while pending:
            for key in pending.pop():
                if key not in abi and key in definitions:
                    abi[key] = definitions[key]
                    pending.append(abi[key])
        return abi

    compare("native ABI", abi(ROOT / "src/garnet/src/GarnetNativeABI.h"), abi(header))


def check_mesa_pm4(mesa_dir):
    local_path = METAL / "core/gm_radv_darwin_abi.h"
    candidates = [
        mesa_dir / "src/amd/vulkan/winsys/amdgpu/radv_darwin_pm4.h",
        mesa_dir / "src/amd/vulkan/winsys/amdgpu/radv_darwin_pm4.c",
        mesa_dir / "src/amd/vulkan/winsys/amdgpu/radv_darwin_scanout.h",
    ]
    existing = [path for path in candidates if path.is_file()]
    if not existing:
        tried = ", ".join(str(p.relative_to(mesa_dir)) for p in candidates)
        raise ValueError(f"missing radv_darwin_compute_pm4_v1 in Mesa ({tried})")

    def extract_defs_and_structs(text):
        defs = {
            name: tokens(value)
            for name, value in re.findall(r"^#define[ \t]+(\w+)[ \t]+([^\n]+)", text, re.M)
        }
        structs = {}
        pattern = re.compile(r"\b(typedef\s+)?struct(?:\s+(\w+))?\s*\{([^{}]+)\}\s*(\w*)\s*;")
        for is_typedef, tag, body, alias in pattern.findall(text):
            if is_typedef and alias:
                structs[alias] = body
                if tag:
                    structs[tag] = body
            elif not is_typedef and tag and not alias:
                structs[tag] = body
        return defs, structs

    def normalize_struct_fields(body, defs):
        out = []
        for decl in body.split(";"):
            decl = decl.strip()
            if not decl:
                continue
            decl = re.sub(r"^struct\s+", "", decl)
            match = re.fullmatch(r"((?:const\s+)?\w+)\s+(.+)", decl)
            if not match:
                raise ValueError(f"unsupported PM4 ABI struct field: {decl}")
            field_type, names = match[1], match[2]
            for field in names.split(","):
                expanded = []
                for tok in tokens(field):
                    if tok in defs:
                        expanded.extend(defs[tok])
                    else:
                        expanded.append(tok)
                norm = tuple(re.sub(r"^(\d+)[uUlL]+$", r"\1", tok) for tok in expanded)
                out.append((field_type, norm))
        return tuple(out)

    local_defs, local_structs = extract_defs_and_structs(code(local_path))
    mesa_texts = [code(path) for path in existing]
    mesa_defs = {}
    mesa_structs = {}
    pm4_source = None
    for path, text in zip(existing, mesa_texts):
        defs, structs = extract_defs_and_structs(text)
        mesa_defs.update(defs)
        mesa_structs.update(structs)
        if pm4_source is None and "radv_darwin_compute_pm4_v1" in structs:
            pm4_source = path

    if pm4_source is None:
        tried = ", ".join(str(p.relative_to(mesa_dir)) for p in candidates)
        raise ValueError(f"missing struct radv_darwin_compute_pm4_v1 in Mesa ({tried})")

    required_structs = (
        "radv_darwin_user_sgpr_loc_v1",
        "radv_darwin_compute_user_sgpr_locs_v1",
        "radv_darwin_compute_pm4_v1",
    )
    local_layouts = {}
    mesa_layouts = {}
    for sname in required_structs:
        if sname not in local_structs:
            raise ValueError(f"{local_path}: missing struct {sname}")
        if sname not in mesa_structs:
            raise ValueError(f"{pm4_source}: missing struct {sname}")
        local_layouts[sname] = normalize_struct_fields(local_structs[sname], local_defs)
        mesa_layouts[sname] = normalize_struct_fields(mesa_structs[sname], mesa_defs)
    compare("radv_darwin_compute_pm4_v1 layout", local_layouts, mesa_layouts)

    combined_mesa = "\n".join(mesa_texts)
    size_match = re.search(
        r"(?:_Static_assert|static_assert|RADV_DARWIN_STATIC_ASSERT)\s*\(\s*sizeof\s*\(\s*(?:struct\s+)?radv_darwin_compute_pm4_v1\s*\)\s*==\s*(\d+)u?\s*,",
        combined_mesa,
    )
    if size_match and int(size_match[1]) != 240:
        raise ValueError(f"{pm4_source}: sizeof(radv_darwin_compute_pm4_v1) assert must be 240 (found {size_match[1]})")
    off_match = re.search(
        r"(?:_Static_assert|static_assert|RADV_DARWIN_STATIC_ASSERT)\s*\(\s*offsetof\s*\(\s*(?:struct\s+)?radv_darwin_compute_pm4_v1\s*,\s*user_sgpr_locs\s*\)\s*==\s*(\d+)u?\s*,",
        combined_mesa,
    )
    if off_match and int(off_match[1]) != 120:
        raise ValueError(f"{pm4_source}: offsetof(radv_darwin_compute_pm4_v1, user_sgpr_locs) assert must be 120 (found {off_match[1]})")


def check_m2vrt(root):
    remote_hdr = root / "crates/garnet-m2vrt/garnet_m2vrt.h"
    if not remote_hdr.is_file():
        if (root / "garnetxlate/garnetxlate.h").is_file():
            raise ValueError(
                f"legacy ABI v3 checkout ({root}/garnetxlate/garnetxlate.h) is removed; "
                "crates/garnet-m2vrt/garnet_m2vrt.h required"
            )
        if (root / "crates/garnetxlate/garnetxlate.h").is_file():
            raise ValueError(
                f"retired crates/garnetxlate checkout ({root}/crates/garnetxlate/garnetxlate.h) is removed; "
                "crates/garnet-m2vrt/garnet_m2vrt.h required"
            )
        raise ValueError(f"missing crates/garnet-m2vrt/garnet_m2vrt.h under {root}")

    local_hdr = METAL / "garnet_m2vrt.h"
    loader_hdr = METAL / "garnet_m2vrt_loader.h"
    bind_hdr = METAL / "garnet_m2vrt_bind.h"
    guard_sh = ROOT / "tools/rdna4/m2vrt-guard.sh"

    if not local_hdr.is_file():
        raise ValueError(f"missing vendored {local_hdr}")
    if remote_hdr.read_bytes() != local_hdr.read_bytes():
        raise ValueError(
            "garnet_m2vrt.h drift: src/garnet-metal/garnet_m2vrt.h != crates/garnet-m2vrt/garnet_m2vrt.h"
        )

    remote_code = code(remote_hdr)
    abi_match = re.search(r"^#define\s+GM2VRT_ABI_VERSION\s+(\d+)u?", remote_code, re.M)
    if not abi_match or int(abi_match[1]) != 2:
        got = abi_match[1] if abi_match else "missing"
        raise ValueError(f"GM2VRT_ABI_VERSION must be 2u (found {got})")

    if "garnetx_" in remote_code:
        raise ValueError("retired garnetx_* symbol found in crates/garnet-m2vrt/garnet_m2vrt.h")

    exported = set(re.findall(r"\b(gm2vrt_[A-Za-z0-9_]+)\s*\(", remote_code))
    if not exported:
        raise ValueError("no gm2vrt_* prototypes found in crates/garnet-m2vrt/garnet_m2vrt.h")

    loader_syms = set()
    if loader_hdr.is_file():
        loader_text = loader_hdr.read_text(encoding="utf-8")
        if "garnetx_" in loader_text:
            raise ValueError("retired garnetx_* reference found in src/garnet-metal/garnet_m2vrt_loader.h")
        loader_syms = set(re.findall(r'"(gm2vrt_[A-Za-z0-9_]+)"', loader_text))

    bind_syms = set()
    if bind_hdr.is_file():
        bind_text = bind_hdr.read_text(encoding="utf-8")
        if "garnetx_" in bind_text:
            raise ValueError("retired garnetx_* reference found in src/garnet-metal/garnet_m2vrt_bind.h")
        bind_syms = set(re.findall(r'"(gm2vrt_[A-Za-z0-9_]+)"', bind_text))

    all_bound = loader_syms | bind_syms
    if loader_hdr.is_file():
        missing = exported - all_bound
        extra = loader_syms - exported
        if missing:
            raise ValueError(f"garnet_m2vrt_loader.h missing dlsym bindings: {', '.join(sorted(missing))}")
        if extra:
            raise ValueError(f"garnet_m2vrt_loader.h binds unknown gm2vrt symbols: {', '.join(sorted(extra))}")

    if guard_sh.is_file():
        guard_match = re.search(r"^REQUIRED_SYMBOLS=\((.*?)\)", guard_sh.read_text(encoding="utf-8"), re.M | re.S)
        if guard_match:
            guard_syms = set(guard_match[1].split())
            retired_guard = sorted(s for s in guard_syms if s.startswith("garnetx_"))
            if retired_guard:
                raise ValueError(f"m2vrt-guard.sh still requires retired symbols: {', '.join(retired_guard)}")
            unbound_guard = sorted(guard_syms - all_bound)
            if unbound_guard and loader_hdr.is_file() and bind_hdr.is_file():
                raise ValueError(
                    f"m2vrt-guard.sh requires symbols unbound in loader/bind headers: {', '.join(unbound_guard)}"
                )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mesa-dir", type=Path, default=os.getenv("GARNET_MESA_SRC") or None)
    parser.add_argument("--m2v-dir", type=Path, default=os.getenv("GARNET_M2V_SRC") or None)
    args = parser.parse_args()
    for suffix in ("MESA_SRC", "M2V_SRC", "M2V_DIR", "RADV_LIB", "XLATE_LIB", "ALLOW_STALE_XLATE"):
        if "RDNA4_" + suffix in os.environ:
            replacement = "M2V_SRC" if suffix == "M2V_DIR" else suffix
            parser.error(f"RDNA4_{suffix} is retired; use GARNET_{replacement}")
    if args.mesa_dir is None or args.m2v_dir is None:
        parser.error("set GARNET_MESA_SRC and GARNET_M2V_SRC or pass both checkout paths")
    try:
        check_mesa(args.mesa_dir / "include/darwin/rdna4_native_abi.h")
        check_mesa_pm4(args.mesa_dir)
        check_m2vrt(args.m2v_dir)
    except (OSError, ValueError, KeyError) as error:
        print(f"check-dep-abi.py: {error}", file=sys.stderr)
        return 1
    print("check-dep-abi.py: native and pure gm2vrt ABI v2 checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
