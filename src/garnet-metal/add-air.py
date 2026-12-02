#!/usr/bin/env python3
"""Minimal AIR shader reflection trimmer and local fixture registration tool."""

import argparse
import hashlib
import json
from pathlib import Path


def trim(d):
    """Strip producer-only noise from translated shader reflection metadata."""
    out = {}
    if "reflection_version" in d:
        out["trimmed_from_reflection_version"] = d["reflection_version"]

    top_keys = (
        "normalized_sampler_coordinates",
        "stage",
        "entry_point",
    )
    for key in top_keys:
        if key in d:
            out[key] = d[key]

    if "bindings" in d:
        trimmed_bindings = []
        for item in d["bindings"]:
            b = {}
            for k in ("kind", "metal_index"):
                if k in item:
                    b[k] = item[k]
            for dkey in ("descriptor", "comparison_descriptor"):
                if dkey in item and isinstance(item[dkey], dict):
                    b[dkey] = {
                        fk: item[dkey][fk]
                        for fk in ("set", "binding", "count")
                        if fk in item[dkey]
                    }
            if "declared_size" in item and item["declared_size"] is not None:
                b["declared_size"] = item["declared_size"]
            if "extent" in item and isinstance(item["extent"], dict):
                ext = {}
                if "Object" in item["extent"] and isinstance(item["extent"]["Object"], dict):
                    obj = item["extent"]["Object"]
                    if "bytes" in obj:
                        ext["Object"] = {"bytes": obj["bytes"]}
                if ext:
                    b["extent"] = ext
            for opt_k in (
                "access",
                "param_index",
                "static_sampler",
                "texture_shape",
                "type_name",
                "embedded_source",
            ):
                if opt_k in item and item[opt_k] is not None:
                    b[opt_k] = item[opt_k]
            trimmed_bindings.append(b)
        out["bindings"] = trimmed_bindings

    tail_keys = (
        "argument_buffer_fields",
        "argument_buffer_roots",
        "argument_resource_tables",
        "buffer_address_table_version",
        "buffer_address_table_bytes",
        "vertex_attributes",
        "local_size",
        "max_work_group_size",
        "kernel_dispatch",
        "function_constants",
        "descriptor_layout",
        "runtime_sampler_specializations",
        "runtime_storage_image_specializations",
    )
    for key in tail_keys:
        if key in d:
            out[key] = d[key]
    return out


def main():
    parser = argparse.ArgumentParser(description="Inspect and register AIR fixture metadata.")
    parser.add_argument("air_file", type=Path, help="Path to AIR bitcode or JSON reflection file")
    parser.add_argument("--trim-json", action="store_true", help="Print trimmed reflection JSON")
    args = parser.parse_args()

    raw = args.air_file.read_bytes()
    if args.trim_json:
        print(json.dumps(trim(json.loads(raw.decode("utf-8"))), indent=2))
        return
    digest = hashlib.sha256(raw).hexdigest()
    print(f"{digest}  {args.air_file} ({len(raw)} bytes)")


if __name__ == "__main__":
    main()
