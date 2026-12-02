#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
"""Verify AMDGarnetPrimaryFramebuffer's IOFramebuffer vtable and KC import exports."""

import argparse
import json
import subprocess
import sys
from pathlib import Path

sys.dont_write_bytecode = True

REPO_ROOT = Path(__file__).resolve().parents[3]
LAYOUT_TOOLS = REPO_ROOT / "tools" / "ioaccel-layout"
if LAYOUT_TOOLS.is_dir():
    sys.path.insert(0, str(LAYOUT_TOOLS))

EXPECTED_OVERRIDES = {
    "~AMDGarnetPrimaryFramebuffer",
    "getMetaClass",
    "probe",
    "start",
    "stop",
    "free",
    "enableController",
    "getPixelFormats",
    "getDisplayModeCount",
    "getDisplayModes",
    "getInformationForDisplayMode",
    "getPixelFormatsForDisplayMode",
    "getPixelInformation",
    "getCurrentDisplayMode",
    "setDisplayMode",
    "getApertureRange",
    "getVRAMRange",
    "getTimingInfoForDisplayMode",
    "getDetailedTimingInformation",
    "validateDetailedTiming",
    "getAttribute",
    "setAttribute",
    "getAttributeForConnection",
    "setAttributeForConnection",
    "getConnectionCount",
    "hasDDCConnect",
    "getDDCBlock",
    "setGammaTable",
    "setCursorImage",
    "setCursorState",
    "setProperties",
    "registerForInterruptType",
    "unregisterInterrupt",
    "setInterruptState",
    "getStartupDisplayMode",
    "doI2CRequest",
    "getPixelFormatsForDisplayMode",
}


def run_nm_symbols(binary: Path) -> tuple[set[str], set[str]]:
    nm = "llvm-nm"
    proc = subprocess.run([nm, "-g", str(binary)], capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        proc = subprocess.run(["nm", "-g", str(binary)], capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        raise RuntimeError(f"nm failed on {binary}: {proc.stderr}")
    defined: set[str] = set()
    undefined: set[str] = set()
    for line in proc.stdout.splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0] == "U":
            undefined.add(parts[1])
        elif len(parts) >= 3:
            defined.add(parts[2])
    return defined, undefined


def verify_with_model(binary: Path, model_path: Path | None, exports_dir: Path | None) -> int:
    defined, undefined = run_nm_symbols(binary)
    vtable_sym = "__ZTV27AMDGarnetPrimaryFramebuffer"
    if vtable_sym not in defined:
        sys.stderr.write(f"FAIL: missing vtable symbol {vtable_sym} in {binary}\n")
        return 1

    if model_path is not None and model_path.is_file():
        import objvt  # type: ignore
        model = json.loads(model_path.read_text())
        fb_model = model.get("classes", {}).get("IOFramebuffer")
        if fb_model:
            expected_nslots = int(fb_model.get("nslots", 350))
            vts = objvt.parse_vtables(str(binary))
            fb_vt = vts.get(vtable_sym)
            if fb_vt is None:
                sys.stderr.write(f"FAIL: objvt could not decode {vtable_sym}\n")
                return 1
            if len(fb_vt) != expected_nslots:
                sys.stderr.write(
                    f"FAIL: {vtable_sym} has {len(fb_vt)} slots, expected {expected_nslots}\n"
                )
                return 1
            print(f"PASS: {vtable_sym} exact {expected_nslots}-slot IOFramebuffer vtable verified")

    if exports_dir is not None and exports_dir.exists():
        import exports as kc_exports  # type: ignore
        known = kc_exports.load(str(exports_dir))
        missing = sorted(sym for sym in undefined if sym not in known)
        if missing:
            sys.stderr.write(f"FAIL: {len(missing)} undefined symbol(s) absent from KC exports:\n")
            for sym in missing[:25]:
                sys.stderr.write(f"  {sym}\n")
            return 1
        print(f"PASS: all {len(undefined)} undefined imports exist in KC exports")
    else:
        print(f"PASS: {vtable_sym} present ({len(undefined)} undefined kernel imports)")

    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Verify AMDGarnetPrimaryFramebuffer IOFramebuffer vtable.")
    parser.add_argument("binary", type=Path, help="Path to linked Garnet Mach-O binary")
    parser.add_argument("--model", type=Path, default=None, help="Optional IOFramebuffer model.json")
    parser.add_argument("--exports", type=Path, default=None, help="Optional KC exports directory/file")
    args = parser.parse_args(argv)

    if not args.binary.is_file():
        sys.stderr.write(f"FAIL: binary not found: {args.binary}\n")
        return 1
    try:
        return verify_with_model(args.binary, args.model, args.exports)
    except Exception as exc:
        sys.stderr.write(f"FAIL: {exc}\n")
        return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
