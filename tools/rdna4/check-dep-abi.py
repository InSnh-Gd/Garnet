#!/usr/bin/env python3
"""Compare the native wire ABI and translator signatures used by Garnet."""

import argparse
import os
from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[2]
METAL = ROOT / "src/garnet-metal"
TYPES = {
    "RDNA4xDep": "rdna4x_cdep",
    "RDNA4xDynamicLibrary": "rdna4x_cdynlib",
    "RDNA4xIntersectionFunction": "rdna4x_cift_fn",
    "RDNA4xBackendCapabilities": "rdna4x_backend_capabilities",
    "GarnetxIcbVertexAttr": "garnetx_icb_vattr_t",
}
PARAM_TYPES = {**TYPES, "rdna4_mesh_cift_fn": "rdna4x_cift_fn"}
V4_TYPES = {
    "GarnetxV4LinkedModule": "rdna4x_v4_linked_t",
    "GarnetxV4DeviceProfile": "rdna4x_v4_device_profile_t",
    "GarnetxV4VertexBufferLayout": "rdna4x_v4_vertex_buffer_layout_t",
    "GarnetxV4VertexAttribute": "rdna4x_v4_vertex_attribute_t",
    "GarnetxV4VertexDescriptor": "rdna4x_v4_vertex_descriptor_t",
    "GarnetxV4CompileOptions": "rdna4x_v4_compile_options_t",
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
                  if re.fullmatch(r"RDNA4N_(?:ABI_(?:VERSION|MINOR)|CAP_\w+|"
                                  r"HW_IP_VCN_UNIFIED|SEQ_RING_VCN|VIDEO_\w+|"
                                  r"INFO_(?:READY|DISPLAY_ACTIVE|KILL_SWITCH))", name)}
        selectors = dict(re.findall(r"^\s*(RDNA4N_SEL_\w+)\s*=\s*([^,}\n]+)", text, re.M))
        selectors.pop("RDNA4N_SEL_COUNT_1_12", None)
        structs = {
            name: tokens(body + suffix)
            for name, body, suffix in re.findall(r"\bstruct\s+(rdna4n_\w+)\s*\{([^{}]+)\}([^;]*);", text)
        }
        abi = {**macros, **{key: tokens(value) for key, value in selectors.items()}, **structs}
        abi["packing"] = tokens(" ".join(re.findall(r"^\s*#\s*pragma\s+pack[^\n]*", text, re.M)))
        pending = list(abi.values())
        while pending:
            for key in pending.pop():
                if key not in abi and key in definitions:
                    abi[key] = definitions[key]
                    pending.append(abi[key])
        return abi

    compare("native ABI", abi(ROOT / "src/garnet/src/GarnetNativeABI.h"), abi(header))


def signature(result, params, type_map=PARAM_TYPES):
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


def check_xlate_v3(root):
    header = code(root / "garnetxlate/garnetxlate.h")
    xlate = code(METAL / "garnet_xlate.h")
    internal = code(METAL / "garnet_metal_internal.h")
    shaders = code(METAL / "garnet_shaders.m")
    rt = code(METAL / "garnet_rt_runtime.m")
    mesh = code(METAL / "garnet_mesh.m")
    expected = set(re.search(r"^REQUIRED_SYMBOLS=\((.*?)\)",
                             (ROOT / "tools/rdna4/xlate-guard.sh").read_text(), re.M | re.S)[1].split())
    exports = {name: signature(result, params) for result, name, params in
               re.findall(r"^([\w ]+)\s+(garnetx_\w+)\s*\(([^()]+)\);", header, re.M)}
    consumer_types = {name: (result, params) for result, name, params in
                      re.findall(r"^\s*(?:typedef\s+)?(\w+)\s*\(\*(\w+)\)\(([^()]+)\);", xlate + internal + mesh, re.M)}
    consumers = {name: signature(*consumer_types[member]) for member, name in
                 re.findall(r'&x->(\w+)\s*=\s*dlsym\(h,\s*"(garnetx_\w+)"\)', xlate)}
    for holder, implementation, declarations in (("RDNA4XL", shaders, internal), ("RDNA4MeshXL", mesh, mesh)):
        stage_types = {member: typedef for typedef, member in
                       re.findall(r"\b(rdna4(?:x|_mesh)_\w+_fn)\s+(\w+)\s*;", declarations)}
        bindings = re.findall(rf'&{holder}\.(\w+)\s*=\s*dlsym\([^,]+,\s*"(garnetx_\w+)"\)', implementation)
        for member, name in bindings:
            actual = signature(*consumer_types[stage_types[member]])
            compare(f"{holder} binding", {name: actual}, {name: exports.get(name)})
            if holder == "RDNA4XL":
                consumers[name] = actual
    for label, actual in (("header exports", exports), ("consumer bindings", consumers)):
        missing = expected - actual.keys()
        if missing:
            raise ValueError(f"{label} missing: {', '.join(sorted(missing))}")
    if not re.search(r"\brdna4x_translate_stage3_fn\s+\w+\s*=", rt):
        raise ValueError("garnetx_translate_stage3: ray-tracing consumer no longer uses the checked typedef")

    for name in ("garnetx_translate_linked", "garnetx_translate_linked_with_capabilities"):
        result, params = consumers[name]
        if params[3:4] == (("const", "void", "*"),):
            consumers[name] = result, params[:3] + (("const", "rdna4x_cdep", "*"),) + params[4:]
    compare("translator signature", {name: consumers[name] for name in expected},
            {name: exports[name] for name in expected})

    layouts = re.compile(r"\btypedef\s+struct(?:\s+\w+)?\s*\{([^{}]+)\}\s*(\w+)\s*;")
    remote = {name: fields(body.strip()) for body, name in layouts.findall(header) if name in TYPES}
    local = {name: fields(body.strip()) for body, name in
             layouts.findall(xlate + internal + code(METAL / "garnet_query_caps.h")) if name in TYPES.values()}
    mesh_layout = {name: fields(body.strip()) for body, name in layouts.findall(mesh) if name == "rdna4_mesh_cift_fn"}
    compare("mesh ABI", mesh_layout, {"rdna4_mesh_cift_fn": local.get("rdna4x_cift_fn")})
    icb_name = "GarnetxIcbVertexAttr"
    icb_legacy_header = fields("uint32_t location, buffer_index, offset, vk_format, step_function, step_rate;")
    icb_path = root / "src/passes/icb_stage.rs"
    if icb_path.is_file():
        rust = code(icb_path)
        record = re.search(r"#\[repr\(C\)\]\s*(?:#\[[^\n]+\]\s*)*pub struct IcbVertexAttr\s*\{([^{}]+)\}", rust)
        if not record:
            raise ValueError("GarnetxIcbVertexAttr: missing repr(C) Rust wire layout")
        rust_types = {"u32": ("uint32_t", ""), "u8": ("uint8_t", ""), "[u8;2]": ("uint8_t", "[2]")}
        icb_wire = tuple(
            (field_type, tokens(name + extent))
            for name, kind in re.findall(r"pub\s+(\w+):\s*([^,]+),", record[1])
            for field_type, extent in (rust_types["".join(tokens(kind))],)
        )
        compare("translator Rust layout", {icb_name: local.get(TYPES[icb_name])}, {icb_name: icb_wire})
        if remote.get(icb_name) == icb_legacy_header:
            remote[icb_name] = icb_wire
    compare("translator layout", local, {local_name: remote.get(name) for name, local_name in TYPES.items()})
    compare("translator ABI", {"GARNETX_ABI_VERSION": version_macro(xlate, "RDNA4X_ABI_VERSION")},
            {"GARNETX_ABI_VERSION": version_macro(header, "GARNETX_ABI_VERSION")})


def check_xlate_v4(root):
    header = code(root / "crates/garnetxlate/garnetxlate.h")
    xlate_v4 = code(METAL / "garnet_xlate_v4.h")
    expected = set(re.search(r"^REQUIRED_SYMBOLS_V4=\((.*?)\)",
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
    optional_v4 = {"garnetx_v4_translate_matmul2d"}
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


def check_xlate(root):
    if (root / "crates/garnetxlate/garnetxlate.h").is_file():
        check_xlate_v4(root)
    elif (root / "garnetxlate/garnetxlate.h").is_file():
        check_xlate_v3(root)
    else:
        raise ValueError(f"missing garnetxlate.h under {root} (checked crates/garnetxlate/ and garnetxlate/)")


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
        check_xlate(args.m2v_dir)
    except (OSError, ValueError, KeyError) as error:
        print(f"check-dep-abi.py: {error}", file=sys.stderr)
        return 1
    print("check-dep-abi.py: native and translator ABI checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
