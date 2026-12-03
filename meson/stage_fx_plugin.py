#!/usr/bin/env python3
"""Stage the reference .garnetfx template plugin bundle for Meson host tests."""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import shutil


PLUGIN_ID = "org.garnet.example.template-fg"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lib", type=Path, required=True)
    parser.add_argument("--plugins-dir", type=Path, required=True)
    parser.add_argument("--tmp-dir", type=Path, required=True)
    parser.add_argument("--stamp", type=Path, required=True)
    args = parser.parse_args(argv)

    lib_src = args.lib.resolve()
    lib_ext = lib_src.suffix.lstrip(".")
    lib_name = f"libgarnet_template_fg.{lib_ext}"
    lib_rel = f"Contents/MacOS/{lib_name}"

    bundle_dir = args.plugins_dir / f"{PLUGIN_ID}.garnetfx"
    macos_dir = bundle_dir / "Contents" / "MacOS"
    res_dir = bundle_dir / "Contents" / "Resources"
    macos_dir.mkdir(parents=True, exist_ok=True)
    res_dir.mkdir(parents=True, exist_ok=True)
    args.tmp_dir.mkdir(parents=True, exist_ok=True)

    lib_dst = bundle_dir / lib_rel
    shutil.copy2(lib_src, lib_dst)
    digest = hashlib.sha256(lib_dst.read_bytes()).hexdigest()

    plist = (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
        '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
        '<plist version="1.0"><dict>\n'
        f"<key>CFBundleIdentifier</key><string>{PLUGIN_ID}</string>\n"
        "<key>CFBundleName</key><string>Garnet Reference Template Frame Generator</string>\n"
        "<key>CFBundleShortVersionString</key><string>1.0.0</string>\n"
        "<key>CFBundlePackageType</key><string>BNDL</string>\n"
        f"<key>CFBundleExecutable</key><string>{lib_name}</string>\n"
        "</dict></plist>\n"
    )
    (bundle_dir / "Contents" / "Info.plist").write_text(plist, encoding="utf-8")

    manifest = {
        "schema_version": 1,
        "abi_version": 1,
        "plugin_id": PLUGIN_ID,
        "display_name": "Garnet Reference Template Frame Generator",
        "version": "1.0.0",
        "vendor": "Garnet Project",
        "library": lib_rel,
        "sha256": digest,
        "interfaces": ["garnet.framegen.v1"],
        "capabilities": ["engine_assisted", "color_only", "multi_frame", "fp16_hdr", "bgra8_sdr"],
    }
    (bundle_dir / "Contents" / "manifest.json").write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
    )
    args.stamp.parent.mkdir(parents=True, exist_ok=True)
    args.stamp.write_text(digest + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
