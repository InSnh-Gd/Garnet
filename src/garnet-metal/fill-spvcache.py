#!/usr/bin/env python3
"""Install translated system shaders into spvcache/<sha256(bitcodeData)>.spv.

usage: fill-spvcache.py <census dir> [--out DIR] [--cold-tar TAR] [--lib NAME ...] [--all-libs] [--only-shas FILE]
Default libraries: SkyLight (SkyLightShaders.air64), QuartzCore (AIR slice), CoreDisplay, CoreImage default.
Every entry is verified fail-closed:
  - sha256(air) == results.tsv key (matches sha256(-[MTLFunction bitcodeData]))
  - SPIR-V header (magic, bound != 0, schema == 0) and full instruction word-count walk
  - optional <spv>.meta.json has non-empty entry_point, string stage, and list bindings
  - two libraries sharing a key must produce byte-identical .spv
  - if --cold-tar is supplied, any matching <sha>.spv / <sha>.meta.json must match byte-for-byte
No sidecar is installed into spvcache/: the bundle reflects the SPIR-V itself.
"""
import argparse
import hashlib
import json
import os
import struct
import sys
import tarfile

DEFAULT_LIBS = [
    "SkyLight__SkyLightShaders.air64",
    "QuartzCore__default",
    "CoreDisplay__default",
    "CoreImage__default",
]


def verify_spv(data: bytes, label: str) -> None:
    if len(data) < 20 or len(data) % 4 != 0:
        raise ValueError(f"{label}: invalid SPIR-V byte length {len(data)}")
    words = len(data) // 4
    hdr = struct.unpack_from("<5I", data, 0)
    if hdr[0] != 0x07230203 or hdr[3] == 0 or hdr[4] != 0:
        raise ValueError(f"{label}: invalid SPIR-V header {hdr!r}")
    p = 5
    while p < words:
        op_word = struct.unpack_from("<I", data, p * 4)[0]
        wc = op_word >> 16
        if wc == 0 or p + wc > words:
            raise ValueError(f"{label}: invalid SPIR-V instruction word count {wc} at word {p}/{words}")
        p += wc


def verify_meta(data: bytes, label: str) -> None:
    try:
        j = json.loads(data.decode("utf-8"))
    except Exception as exc:
        raise ValueError(f"{label}: invalid JSON ({exc})") from exc
    if (
        not isinstance(j, dict)
        or not isinstance(j.get("entry_point"), str)
        or not j["entry_point"]
        or not isinstance(j.get("stage"), str)
        or not isinstance(j.get("bindings"), list)
    ):
        raise ValueError(f"{label}: meta.json missing entry_point/stage/bindings")


def load_cold_tar(path: str) -> dict:
    ref = {}
    with tarfile.open(path, "r:*") as tf:
        for member in tf.getmembers():
            if not member.isfile():
                continue
            name = os.path.basename(member.name)
            if name.endswith(".spv") or name.endswith(".meta.json"):
                f = tf.extractfile(member)
                if f is not None:
                    ref[name] = f.read()
    return ref


def main(argv: list) -> int:
    ap = argparse.ArgumentParser(description="Verify and install translated system shaders into spvcache/.")
    ap.add_argument("census_dir", help="Census directory containing air/ and res/")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "spvcache"),
                    help="Target spvcache directory")
    ap.add_argument("--cold-tar", help="Optional target cold-shaders.tar for fail-closed byte-equality check")
    ap.add_argument("--lib", action="append", default=[], help="Additional system library name under res/")
    ap.add_argument("--all-libs", action="store_true", help="Include every library directory found under res/")
    ap.add_argument("--only-shas", help="Optional file of 64-char hex SHAs to restrict installation")
    args = ap.parse_args(argv)

    root = os.path.expanduser(args.census_dir)
    res_root = os.path.join(root, "res")
    libs = list(DEFAULT_LIBS)
    for extra in args.lib:
        if extra not in libs:
            libs.append(extra)
    if args.all_libs and os.path.isdir(res_root):
        for name in sorted(os.listdir(res_root)):
            if name not in libs and os.path.isfile(os.path.join(res_root, name, "results.tsv")):
                libs.append(name)

    only_shas = None
    if args.only_shas:
        only_shas = set()
        with open(args.only_shas, "r", encoding="utf-8") as fh:
            for line in fh:
                tok = line.strip().split()
                if tok and len(tok[0]) == 64:
                    only_shas.add(tok[0])

    cold_ref = load_cold_tar(args.cold_tar) if args.cold_tar else {}
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)

    seen = {}
    installed = 0
    dup = 0
    cold_checked = 0

    for lib in libs:
        tsv = os.path.join(res_root, lib, "results.tsv")
        if not os.path.isfile(tsv):
            raise FileNotFoundError(f"missing census table: {tsv}")
        with open(tsv, "r", encoding="utf-8") as fh:
            rows = [line.rstrip("\n").split("\t") for line in fh][1:]
        for r in rows:
            if len(r) < 6:
                continue
            f, _name, _stage, _size, sha, cls = r[:6]
            if cls != "OK":
                continue
            if only_shas is not None and sha not in only_shas:
                continue
            air_path = os.path.join(root, "air", lib, f)
            spv_path = os.path.join(res_root, lib, "spv", f.replace(".air", ".spv"))
            meta_path = spv_path[:-4] + ".meta.json"

            with open(air_path, "rb") as af:
                got = hashlib.sha256(af.read()).hexdigest()
            if got != sha:
                raise ValueError(f"{lib}/{f}: air sha {got} != results {sha}")

            with open(spv_path, "rb") as sf:
                spv_bytes = sf.read()
            verify_spv(spv_bytes, spv_path)

            meta_bytes = None
            if os.path.isfile(meta_path):
                with open(meta_path, "rb") as mf:
                    meta_bytes = mf.read()
                verify_meta(meta_bytes, meta_path)

            if (sha + ".spv") in cold_ref:
                if cold_ref[sha + ".spv"] != spv_bytes:
                    raise ValueError(f"{lib}/{f}: {sha}.spv differs from --cold-tar target output")
                cold_checked += 1
            if meta_bytes is not None and (sha + ".meta.json") in cold_ref:
                if cold_ref[sha + ".meta.json"] != meta_bytes:
                    raise ValueError(f"{lib}/{f}: {sha}.meta.json differs from --cold-tar target output")

            if sha in seen:
                if seen[sha] != spv_bytes:
                    raise ValueError(f"{lib}/{f}: key {sha} has two different .spv outputs")
                dup += 1
                continue
            seen[sha] = spv_bytes
            with open(os.path.join(out, sha + ".spv"), "wb") as wf:
                wf.write(spv_bytes)
            installed += 1

    total = len([x for x in os.listdir(out) if x.endswith(".spv")])
    print(
        f"installed {installed} spvcache entries ({dup} duplicate keys skipped, "
        f"{cold_checked} cold-tar byte-verified); spvcache now {total} files"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
