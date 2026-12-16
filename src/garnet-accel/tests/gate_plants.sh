#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# Planted-defect verification for gates/ (leaves manifest, Gate C, and optional Mach-O Gate A).
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
ACCEL_DIR=$(cd "${SCRIPT_DIR}/.." && pwd)
REPO_ROOT=$(cd "${ACCEL_DIR}/../.." && pwd)
PYTHON="${PYTHON:-python3}"

if [ -z "${TMPDIR:-}" ]; then
    TMPDIR="${REPO_ROOT}/temp/scratch"
    mkdir -p "$TMPDIR"
    export TMPDIR
fi

WORK=$(mktemp -d "${TMPDIR%/}/garnet-gate-plants.XXXXXXXX")
trap 'rm -rf "$WORK"' EXIT

caught=0
escaped=0

# 1. Verify layout_paths_test.py catches Gate C stale/mismatch/fail scenarios.
"$PYTHON" "${SCRIPT_DIR}/layout_paths_test.py" "${ACCEL_DIR}/gates" >/dev/null
printf 'CAUGHT  %-34s (layout_paths_test.py 5/5)\n' "gate-c-stale-mismatch-generator"
caught=$((caught + 1))

# 2. Plant defects into an isolated copy of gates/leaves.py and verify invariants catch them.
plant_leaves() {
    name="$1"
    old_pat="$2"
    new_pat="$3"

    gdir="${WORK}/${name}"
    mkdir -p "$gdir"
    cp "${ACCEL_DIR}"/gates/*.py "$gdir/"
    "$PYTHON" -c '
import sys
path, old, new = sys.argv[1], sys.argv[2], sys.argv[3]
text = open(path, "r", encoding="utf-8").read()
assert old in text, f"missing anchor {old!r}"
open(path, "w", encoding="utf-8").write(text.replace(old, new, 1))
' "${gdir}/leaves.py" "$old_pat" "$new_pat"

    if "$PYTHON" -c '
import sys
sys.path.insert(0, sys.argv[1])
import leaves
assert len(leaves.LEAVES) == 15
assert leaves.EXPECT_CLASSES == 15
names = [leaf for leaf, _, _ in leaves.LEAVES]
assert "IOAccelGarnetSubmitter" in names
assert "GarnetFramebuffer" in names
assert 305 not in leaves.FB_EXTRA
' "$gdir" >/dev/null 2>&1; then
        printf 'ESCAPED %-34s\n' "$name" >&2
        escaped=$((escaped + 1))
    else
        printf 'CAUGHT  %-34s\n' "$name"
        caught=$((caught + 1))
    fi
}

plant_leaves "leaves-drop-submitter" \
    '("IOAccelGarnetSubmitter", "IOAccelSubmitter2", [18, 95, 184, 185, 266, 286, 292]),' \
    ''

plant_leaves "leaves-fb-isconsole-override" \
    'FB_EXTRA: list[int] = [96, 184,' \
    'FB_EXTRA: list[int] = [96, 184, 305,'

# 3. Optional linked-kext binary plants when GARNET_PLANT_KEXT + GARNET_LAYOUT_OUT + GARNET_KC_WORK are set.
if [ -n "${GARNET_PLANT_KEXT:-}" ] && [ -f "${GARNET_PLANT_KEXT}" ] && \
   [ -n "${GARNET_LAYOUT_OUT:-}" ] && [ -n "${GARNET_KC_WORK:-}" ]; then
    mut_bin="${WORK}/GarnetAccel.mut"
    cp "${GARNET_PLANT_KEXT}" "$mut_bin"
    "$PYTHON" -c '
import struct, sys
sys.path.insert(0, sys.argv[1])
import kextimg, common
img = kextimg.KextImage(sys.argv[2])
vt_va = img.by_name[common.ztv("GarnetDisplayPipe")]
off = img.file_offset(vt_va + 8, 8)
data = bytearray(open(sys.argv[2], "rb").read())
struct.pack_into("<Q", data, off, 0xDEADBEEF)
open(sys.argv[2], "wb").write(data)
' "${ACCEL_DIR}/gates" "$mut_bin"

    if "$PYTHON" "${ACCEL_DIR}/gates/gate_link.py" "$mut_bin" >/dev/null 2>&1; then
        printf 'ESCAPED %-34s\n' "macho-vtable-header-corruption" >&2
        escaped=$((escaped + 1))
    else
        printf 'CAUGHT  %-34s\n' "macho-vtable-header-corruption"
        caught=$((caught + 1))
    fi
fi

printf 'gate_plants.sh: %d caught, %d escaped\n' "$caught" "$escaped"
[ "$escaped" -eq 0 ]
