#!/usr/bin/env python3
"""Configure-time version SSOT bridge for Meson.

Delegates all validation and metadata resolution to tools/build/sync-version.py
so VERSION.json stays the single source of truth.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import sys


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo-root", type=Path, required=True)
    parser.add_argument("--field", default=None, help="Print a single metadata field and exit")
    args = parser.parse_args(argv)

    repo_root = args.repo_root.resolve()
    sync_script = repo_root / "tools" / "build" / "sync-version.py"
    proc = subprocess.run(
        [sys.executable, str(sync_script), "--repo-root", str(repo_root), "--print-json"],
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        sys.stderr.write(proc.stderr or f"sync-version.py failed with exit {proc.returncode}\n")
        return proc.returncode

    meta = json.loads(proc.stdout)
    abi = meta["abi"]
    flat = {
        "semver_str": str(meta["semver_str"]),
        "display_version": str(meta["display_version"]),
        "apple_kext_version": str(meta["apple_kext_version"]),
        "bundle_build": str(meta["bundle_build"]),
        "channel": str(meta["channel"]),
        "prerelease": str(meta["prerelease"]),
        "git_sha_short": str(meta["git_sha_short"]),
        "build_uuid": str(meta["build_uuid"]),
        "min_darwin_kernel": str(meta["min_darwin_kernel"]),
        "max_darwin_kernel": str(meta["max_darwin_kernel"]),
        "abi_native_grnt": str(abi["native_grnt"]),
        "abi_metal_ops": str(abi["metal_ops"]),
        "abi_display_ops": str(abi["display_ops"]),
        "abi_m2vrt_abi": str(abi["m2vrt_abi"]),
        "abi_fx_plugin": str(abi["fx_plugin"]),
    }

    if args.field is not None:
        if args.field not in flat:
            sys.stderr.write(f"query_version.py: unknown field {args.field!r}\n")
            return 2
        print(flat[args.field])
        return 0

    for key, val in flat.items():
        print(f"{key}={val}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
