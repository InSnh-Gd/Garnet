#!/usr/bin/env bash
# curate-ws-spvcache.sh - Curate and validate ABI v4 WindowServer SPIR-V cache
# entries for read-only packaging in GarnetMetal.bundle/Contents/Resources/spvcache.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage:
  curate-ws-spvcache.sh --from <src-dir> [--dest <dest-dir>] [--max-entries N] [--max-bytes BYTES] [--dry-run]
  curate-ws-spvcache.sh --check [--dest <dest-dir>] [--max-bytes BYTES]

Options:
  --from DIR        Source spvcache directory (e.g. captured WindowServer ABI v4 cache)
  --dest DIR        Destination directory (default: <repo>/src/garnet-metal/spvcache)
  --max-entries N   Maximum render/compute entries to copy (default: 100)
  --max-bytes B     Maximum total byte budget across all curated files (default: 5242880)
  --dry-run         Validate and report selected entries without modifying --dest
  --check           Validate existing files in --dest (empty directory passes)
  -h, --help        Show this message
EOF
}

script_dir=$(cd "$(dirname "$0")" && pwd -P)
repo_root=$(cd "$script_dir/../.." && pwd -P)
src_dir=""
dest_dir="$repo_root/src/garnet-metal/spvcache"
max_entries=100
max_bytes=5242880
dry_run=0
check_only=0

while [ "$#" -gt 0 ]; do
    case "$1" in
        --from)
            [ "$#" -ge 2 ] || { echo "curate-ws-spvcache.sh: --from requires a directory" >&2; exit 2; }
            src_dir="$2"
            shift 2
            ;;
        --dest)
            [ "$#" -ge 2 ] || { echo "curate-ws-spvcache.sh: --dest requires a directory" >&2; exit 2; }
            dest_dir="$2"
            shift 2
            ;;
        --max-entries)
            [ "$#" -ge 2 ] || { echo "curate-ws-spvcache.sh: --max-entries requires an integer" >&2; exit 2; }
            max_entries="$2"
            shift 2
            ;;
        --max-bytes)
            [ "$#" -ge 2 ] || { echo "curate-ws-spvcache.sh: --max-bytes requires an integer" >&2; exit 2; }
            max_bytes="$2"
            shift 2
            ;;
        --dry-run)
            dry_run=1
            shift
            ;;
        --check)
            check_only=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "curate-ws-spvcache.sh: unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

case "$max_entries" in
    ''|*[!0-9]*) echo "curate-ws-spvcache.sh: invalid --max-entries: $max_entries" >&2; exit 2 ;;
esac
case "$max_bytes" in
    ''|*[!0-9]*) echo "curate-ws-spvcache.sh: invalid --max-bytes: $max_bytes" >&2; exit 2 ;;
esac

if [ "$check_only" -eq 0 ] && [ -z "$src_dir" ]; then
    echo "curate-ws-spvcache.sh: specify --from <dir> or --check" >&2
    usage >&2
    exit 2
fi

python3 - "$src_dir" "$dest_dir" "$max_entries" "$max_bytes" "$dry_run" "$check_only" <<'PY'
import json
import os
import shutil
import struct
import sys

src_dir, dest_dir, max_entries_s, max_bytes_s, dry_run_s, check_only_s = sys.argv[1:7]
max_entries = int(max_entries_s)
max_bytes = int(max_bytes_s)
dry_run = bool(int(dry_run_s))
check_only = bool(int(check_only_s))

SPV_MAGIC = 0x07230203


def fail(msg):
    sys.stderr.write(f"curate-ws-spvcache.sh: {msg}\n")
    sys.exit(1)


def is_valid_spv(path):
    if os.path.islink(path) or not os.path.isfile(path):
        return False
    size = os.path.getsize(path)
    if size < 20 or (size % 4) != 0:
        return False
    with open(path, "rb") as f:
        hdr = f.read(4)
    if len(hdr) != 4:
        return False
    return struct.unpack("<I", hdr)[0] == SPV_MAGIC


def is_valid_v4_meta(path):
    if os.path.islink(path) or not os.path.isfile(path):
        return False
    try:
        with open(path, "r", encoding="utf-8") as f:
            doc = json.load(f)
    except Exception:
        return False
    if not isinstance(doc, dict):
        return False
    abi = doc.get("abi_version")
    if abi is not None and abi != 4:
        return False
    if abi == 4:
        return True
    return isinstance(doc.get("bind_plan"), dict) or isinstance(doc.get("stages"), list)


def scan_entries(directory):
    if not os.path.isdir(directory):
        fail(f"directory does not exist: {directory}")
    entries = []
    names = sorted(os.listdir(directory))
    meta_files = [n for n in names if n.endswith(".meta.json")]
    for meta_name in meta_files:
        stem = meta_name[:-len(".meta.json")]
        meta_path = os.path.join(directory, meta_name)
        if not is_valid_v4_meta(meta_path):
            continue
        v_name = stem + ".v.spv"
        f_name = stem + ".f.spv"
        s_name = stem + ".spv"
        v_path = os.path.join(directory, v_name)
        f_path = os.path.join(directory, f_name)
        s_path = os.path.join(directory, s_name)
        files = []
        is_render_pair = False
        if os.path.exists(v_path):
            if not is_valid_spv(v_path):
                continue
            files.append(v_name)
            if os.path.exists(f_path):
                if not is_valid_spv(f_path):
                    continue
                files.append(f_name)
            is_render_pair = True
        elif os.path.exists(s_path):
            if not is_valid_spv(s_path):
                continue
            files.append(s_name)
        else:
            continue
        files.append(meta_name)
        total_size = sum(os.path.getsize(os.path.join(directory, fn)) for fn in files)
        entries.append((0 if is_render_pair else 1, total_size, stem, files))
    # Prefer render pairs first, then smaller entries so more shaders fit within budget.
    entries.sort(key=lambda item: (item[0], item[1], item[2]))
    return entries


if check_only:
    if not os.path.isdir(dest_dir):
        fail(f"destination spvcache directory missing: {dest_dir}")
    all_files = sorted(os.listdir(dest_dir))
    spv_files = [n for n in all_files if n.endswith(".spv")]
    meta_files = [n for n in all_files if n.endswith(".meta.json")]
    total = 0
    for fn in spv_files:
        full = os.path.join(dest_dir, fn)
        if not is_valid_spv(full):
            fail(f"invalid SPIR-V file in {dest_dir}: {fn}")
        stem = fn
        if stem.endswith(".v.spv"):
            stem = stem[:-6]
        elif stem.endswith(".f.spv"):
            stem = stem[:-6]
        else:
            stem = stem[:-4]
        if not os.path.isfile(os.path.join(dest_dir, stem + ".meta.json")):
            fail(f"missing metadata for {fn}")
        total += os.path.getsize(full)
    for fn in meta_files:
        full = os.path.join(dest_dir, fn)
        if not is_valid_v4_meta(full):
            fail(f"invalid ABI v4 metadata in {dest_dir}: {fn}")
        stem = fn[:-len(".meta.json")]
        if not (os.path.isfile(os.path.join(dest_dir, stem + ".spv")) or
                os.path.isfile(os.path.join(dest_dir, stem + ".v.spv"))):
            fail(f"orphaned metadata without SPIR-V in {dest_dir}: {fn}")
        total += os.path.getsize(full)
    if total > max_bytes:
        fail(f"spvcache size {total} exceeds budget {max_bytes}")
    print(f"curate-ws-spvcache.sh: CHECK PASS ({len(spv_files)} spv, {len(meta_files)} meta, {total} bytes)")
    sys.exit(0)

candidates = scan_entries(src_dir)
selected = []
used_bytes = 0
for kind, size, stem, files in candidates:
    if len(selected) >= max_entries:
        break
    if used_bytes + size > max_bytes:
        continue
    selected.append((stem, size, files))
    used_bytes += size

if dry_run:
    print(f"curate-ws-spvcache.sh: DRY RUN selected {len(selected)} entries ({used_bytes} / {max_bytes} bytes) from {src_dir}")
    sys.exit(0)

os.makedirs(dest_dir, exist_ok=True)
for existing in os.listdir(dest_dir):
    if existing.endswith(".spv") or existing.endswith(".meta.json"):
        os.unlink(os.path.join(dest_dir, existing))

copied_files = 0
for stem, size, files in selected:
    for fn in files:
        src_p = os.path.join(src_dir, fn)
        dst_p = os.path.join(dest_dir, fn)
        shutil.copyfile(src_p, dst_p)
        os.chmod(dst_p, 0o644)
        copied_files += 1

print(f"curate-ws-spvcache.sh: curated {len(selected)} entries ({copied_files} files, {used_bytes} bytes) into {dest_dir}")
PY
