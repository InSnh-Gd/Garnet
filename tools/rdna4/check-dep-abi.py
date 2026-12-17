#!/usr/bin/env python3
"""Compare the native wire ABI and translator signatures used by Garnet."""

import argparse
import os
from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[2]
METAL = ROOT / "src/garnet-metal"
V4_TYPES = {
    "GarnetxV4LinkedModule": "rdna4x_v4_linked_t",
    "GarnetxV4DeviceProfile": "rdna4x_v4_device_profile_t",
    "GarnetxV4VertexBufferLayout": "rdna4x_v4_vertex_buffer_layout_t",
    "GarnetxV4VertexAttribute": "rdna4x_v4_vertex_attribute_t",
    "GarnetxV4VertexDescriptor": "rdna4x_v4_vertex_descriptor_t",
    "GarnetxV4CompileOptions": "rdna4x_v4_compile_options_t",
}
V5_TYPES = {
    **V4_TYPES,
    "GarnetxV4Module": "rdna4x_v4_module_t",
    "GarnetxV4LinkedHandle": "rdna4x_v4_linked_handle_t",
    "GarnetxV5DeviceProfile": "rdna4x_v5_device_profile_t",
    "GarnetxV5ColorAttachment": "rdna4x_v5_color_attachment_t",
    "GarnetxV5TessellationDesc": "rdna4x_v5_tessellation_desc_t",
    "GarnetxV5PrivateRenderState": "rdna4x_v5_private_render_state_t",
    "GarnetxV5StageSpec": "rdna4x_v5_stage_spec_t",
    "GarnetxV5ComputePipelineDesc": "rdna4x_v5_compute_desc_t",
    "GarnetxV5TilePipelineDesc": "rdna4x_v5_tile_desc_t",
    "GarnetxV5RenderPipelineDesc": "rdna4x_v5_render_desc_t",
    "GarnetxV5MeshPipelineDesc": "rdna4x_v5_mesh_desc_t",
}
V4_RUST_TYPES = {
    "u32": ("uint32_t", ""),
    "u64": ("uint64_t", ""),
    "usize": ("size_t", ""),
    "*constu8": ("const uint8_t", "*"),
    "[u32;8]": ("uint32_t", "[8]"),
    "*constGarnetxV4VertexBufferLayout": ("const rdna4x_v4_vertex_buffer_layout_t", "*"),
    "*constGarnetxV4VertexAttribute": ("const rdna4x_v4_vertex_attribute_t", "*"),
    "*constGarnetxV4VertexDescriptor": ("const rdna4x_v4_vertex_descriptor_t", "*"),
}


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


def signature(result, params, type_map=V4_TYPES):
    def parameter(decl):
        match = re.fullmatch(r"\s*((?:const\s+)?\w+(?:\s*\*)*)\s*(?:[A-Za-z_]\w*)?\s*", decl)
        if not match:
            raise ValueError(f"unsupported ABI parameter: {decl}")
        return tuple(type_map.get(token, token) for token in tokens(match[1]))

    return tokens(result), tuple(parameter(decl) for decl in params.split(","))


def fields(body, type_map=None):
    out = []
    for decl in body.split(";"):
        decl = decl.strip()
        if not decl:
            continue
        match = re.fullmatch(r"((?:const\s+)?\w+)\s+(.+)", decl)
        if not match:
            raise ValueError(f"unsupported ABI struct field: {decl}")
        parts = match[1].split()
        if type_map:
            parts = [type_map.get(tok, tok) for tok in parts]
        field_type, names = " ".join(parts), match[2]
        for field in names.split(","):
            out.append((field_type, tokens(field)))
    return tuple(out)


def version_macro(text, key):
    match = re.search(rf"^#define\s+{key}\s+(\w+)", text, re.M)
    if not match:
        raise ValueError(f"missing macro {key}")
    return match[1]


def check_xlate_v4(root):
    header = code(root / "crates/garnetxlate/garnetxlate.h")
    xlate_v4 = code(METAL / "garnet_xlate_v4.h")
    expected = set(re.search(r"^REQUIRED_SYMBOLS=\((.*?)\)",
                             (ROOT / "tools/rdna4/xlate-guard.sh").read_text(), re.M | re.S)[1].split())
    exports = {name: signature(result, params, V4_TYPES) for result, name, params in
               re.findall(r"^([\w ]+)\s+(garnetx_\w+)\s*\(([^()]+)\);", header, re.M)}
    consumer_types = {name: (result, params) for result, name, params in
                      re.findall(r"^\s*(?:typedef\s+)?(\w+)\s*\(\*(\w+)\)\(([^()]+)\);", xlate_v4, re.M)}
    consumers = {name: signature(*consumer_types[member], V4_TYPES) for member, name in
                 re.findall(r'&x->(\w+)\s*=\s*dlsym\(h,\s*"(garnetx_\w+)"\)', xlate_v4)}
    for label, actual in (("v4 header exports", exports), ("v4 consumer bindings", consumers)):
        missing = expected - actual.keys()
        if missing:
            raise ValueError(f"{label} missing: {', '.join(sorted(missing))}")
    compare("translator v4 signature", {name: consumers[name] for name in expected},
            {name: exports[name] for name in expected})
    optional_v4 = {
        "garnetx_v4_translate_matmul2d",
        "garnetx_v4_rt_pipeline_profile",
        "garnetx_v4_lower_rt_raygen",
        "garnetx_v4_lower_rt_stage",
    }
    present_optional = optional_v4 & exports.keys()
    if present_optional:
        missing_opt = present_optional - consumers.keys()
        if missing_opt:
            raise ValueError(f"v4 optional consumer bindings missing: {', '.join(sorted(missing_opt))}")
        compare("translator v4 optional signature", {name: consumers[name] for name in present_optional},
                {name: exports[name] for name in present_optional})

    remote_feats = {name: int(bit) for name, bit in
                    re.findall(r"^#define\s+GARNETX_V4_FEAT_(\w+)\s+\([^<]*<<\s*(\d+)\)", header, re.M)}
    local_feats = {name: int(bit) for name, bit in
                   re.findall(r"^#define\s+RDNA4X_V4_FEAT_(\w+)\s+\([^<]*<<\s*(\d+)\)", xlate_v4, re.M)}
    if remote_feats:
        compare("translator v4 feature bit", {k: local_feats.get(k) for k in remote_feats}, remote_feats)

    remote_opts = {name: int(bit) for name, bit in
                   re.findall(r"^#define\s+GARNETX_V4_OPT_(\w+)\s+\([^<]*<<\s*(\d+)\)", header, re.M)}
    local_opts = {name: int(bit) for name, bit in
                  re.findall(r"^#define\s+RDNA4X_V4_OPT_(\w+)\s+\([^<]*<<\s*(\d+)\)", xlate_v4, re.M)}
    if not remote_opts:
        raise ValueError("missing GARNETX_V4_OPT_* definitions in translator header")
    if not local_opts:
        raise ValueError("missing RDNA4X_V4_OPT_* definitions in host header")
    missing_remote_opts = sorted(local_opts.keys() - remote_opts.keys())
    if missing_remote_opts:
        missing_names = ", ".join(f"GARNETX_V4_OPT_{name}" for name in missing_remote_opts)
        raise ValueError(f"translator v4 opt bit missing host OPT definitions: {missing_names}")
    compare("translator v4 opt bit", local_opts, {k: remote_opts[k] for k in local_opts})

    layouts = re.compile(r"\btypedef\s+struct(?:\s+\w+)?\s*\{([^{}]+)\}\s*(\w+)\s*;")
    remote = {name: fields(body.strip(), V4_TYPES) for body, name in layouts.findall(header) if name in V4_TYPES}
    local = {name: fields(body.strip()) for body, name in layouts.findall(xlate_v4) if name in V4_TYPES.values()}
    compare("translator v4 layout", local, {local_name: remote.get(name) for name, local_name in V4_TYPES.items()})

    rust_src = ""
    for rel in ("crates/garnetxlate/src/lib.rs", "crates/garnetxlate/src/device_profile.rs"):
        path = root / rel
        if path.is_file():
            rust_src += "\n" + code(path)
    if rust_src:
        for remote_name, local_name in V4_TYPES.items():
            record = re.search(
                rf"#\[repr\(C\)\]\s*(?:#\[[^\n]+\]\s*)*pub struct {remote_name}\s*\{{([^{{}}]+)\}}",
                rust_src,
            )
            if not record:
                raise ValueError(f"{remote_name}: missing repr(C) Rust wire layout")
            rust_wire = []
            for fname, kind in re.findall(r"pub\s+(\w+):\s*([^,]+),", record[1]):
                field_type, extent = V4_RUST_TYPES["".join(tokens(kind))]
                toks = tokens("*" + fname) if extent == "*" else tokens(fname + extent)
                rust_wire.append((field_type, toks))
            compare("translator v4 Rust layout", {remote_name: local.get(local_name)}, {remote_name: tuple(rust_wire)})

    compare("translator v4 ABI", {"GARNETX_ABI_VERSION": version_macro(xlate_v4, "RDNA4X_V4_ABI_VERSION")},
            {"GARNETX_ABI_VERSION": version_macro(header, "GARNETX_ABI_VERSION")})

    if "garnetx_v5_abi_version" in exports:
        check_xlate_v5(header, layouts)


def check_xlate_v5(header, layouts):
    xlate_v5 = code(METAL / "garnet_xlate_v5.h")
    v5_exports = {name: signature(result, params, V5_TYPES) for result, name, params in
                  re.findall(r"^([\w ]+)\s+(garnetx_v5_\w+)\s*\(([^()]+)\);", header, re.M)}
    v5_ctypes = {name: (result, params) for result, name, params in
                 re.findall(r"^\s*(?:typedef\s+)?(\w+)\s*\(\*(\w+)\)\(([^()]+)\);", xlate_v5, re.M)}
    v5_consumers = {name: signature(*v5_ctypes[member], V5_TYPES) for member, name in
                    re.findall(r'&x5->(\w+)\s*=\s*dlsym\([^,]+,\s*"(garnetx_v5_\w+)"\)', xlate_v5)}
    compare("translator v5 signature", v5_consumers, v5_exports)
    v5_only = {k: v for k, v in V5_TYPES.items() if k.startswith("GarnetxV5")}
    remote_v5 = {name: fields(body.strip(), V5_TYPES) for body, name in layouts.findall(header) if name in v5_only}
    local_v5 = {name: fields(body.strip(), V5_TYPES) for body, name in layouts.findall(xlate_v5) if name in v5_only.values()}
    compare("translator v5 layout", local_v5, {local_name: remote_v5.get(name) for name, local_name in v5_only.items()})


def check_m2vrt(root):
    remote_hdr = root / "crates/garnet-m2vrt/garnet_m2vrt.h"
    local_hdr = METAL / "garnet_m2vrt.h"
    loader_hdr = METAL / "garnet_m2vrt_loader.h"
    if not local_hdr.is_file():
        raise ValueError(f"missing vendored {local_hdr}")
    if remote_hdr.read_bytes() != local_hdr.read_bytes():
        raise ValueError("garnet_m2vrt.h drift: src/garnet-metal/garnet_m2vrt.h != crates/garnet-m2vrt/garnet_m2vrt.h")
    remote_code = code(remote_hdr)
    exported = set(re.findall(r"\b(gm2vrt_[A-Za-z0-9_]+)\s*\(", remote_code))
    if not exported:
        raise ValueError("no gm2vrt_* prototypes found in crates/garnet-m2vrt/garnet_m2vrt.h")
    if loader_hdr.is_file():
        loader_syms = set(re.findall(r'"(gm2vrt_[A-Za-z0-9_]+)"', loader_hdr.read_text(encoding="utf-8")))
        missing = exported - loader_syms
        extra = loader_syms - exported
        if missing:
            raise ValueError(f"garnet_m2vrt_loader.h missing dlsym bindings: {', '.join(sorted(missing))}")
        if extra:
            raise ValueError(f"garnet_m2vrt_loader.h binds unknown gm2vrt symbols: {', '.join(sorted(extra))}")


def check_xlate(root):
    if (root / "crates/garnet-m2vrt/garnet_m2vrt.h").is_file():
        check_m2vrt(root)
    elif (root / "crates/garnetxlate/garnetxlate.h").is_file() and (METAL / "garnet_xlate_v4.h").is_file():
        check_xlate_v4(root)
    elif (root / "garnetxlate/garnetxlate.h").is_file():
        raise ValueError(f"legacy ABI v3 checkout ({root}/garnetxlate/garnetxlate.h) is removed; crates/garnet-m2vrt/garnet_m2vrt.h required")
    else:
        raise ValueError(f"missing crates/garnet-m2vrt/garnet_m2vrt.h under {root}")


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
        check_xlate(args.m2v_dir)
    except (OSError, ValueError, KeyError) as error:
        print(f"check-dep-abi.py: {error}", file=sys.stderr)
        return 1
    print("check-dep-abi.py: native and translator ABI checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
