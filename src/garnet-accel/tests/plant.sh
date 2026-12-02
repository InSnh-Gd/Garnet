#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# Planted-defect verification harness: mutates isolated copies of GarnetAccel
# pure policy / metadata and asserts every fail-open defect is caught.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
ACCEL_DIR=$(cd "${SCRIPT_DIR}/.." && pwd)
REPO_ROOT=$(cd "${ACCEL_DIR}/../.." && pwd)
CXX="${CXX:-clang++}"
PYTHON="${PYTHON:-python3}"

if [ -z "${TMPDIR:-}" ]; then
    TMPDIR="${REPO_ROOT}/temp/scratch"
    mkdir -p "$TMPDIR"
    export TMPDIR
fi

WORK=$(mktemp -d "${TMPDIR%/}/garnet-accel-plants.XXXXXXXX")
trap 'rm -rf "$WORK"' EXIT

pass_count=0
fail_count=0

run_plant() {
    name="$1"
    target_rel="$2"
    old_pat="$3"
    new_pat="$4"
    suite="$5"

    case_dir="${WORK}/${name}"
    mkdir -p "${case_dir}/src" "${case_dir}/tests" "${case_dir}/bin"
    cp "${ACCEL_DIR}/Info.plist" "${case_dir}/Info.plist"
    cp "${ACCEL_DIR}/INSTALL.md" "${case_dir}/INSTALL.md"
    cp "${ACCEL_DIR}/src/garnetaccel_pure.h" "${case_dir}/src/"
    cp "${ACCEL_DIR}/src/accel_latebind_pure.h" "${case_dir}/src/"
    cp "${ACCEL_DIR}/src/GarnetMetalOps.h" "${case_dir}/src/"
    cp "${ACCEL_DIR}/src/GarnetDisplayOps.h" "${case_dir}/src/"
    cp "${ACCEL_DIR}/src/kmod_info.c" "${case_dir}/src/"
    cp "${SCRIPT_DIR}/host_test.cpp" "${case_dir}/tests/"
    cp "${SCRIPT_DIR}/accel_latebind_test.cpp" "${case_dir}/tests/"

    "$PYTHON" -c '
import sys
path, old, new = sys.argv[1], sys.argv[2], sys.argv[3]
text = open(path, "r", encoding="utf-8").read()
if old not in text:
    sys.stderr.write(f"plant anchor not found in {path}: {old!r}\n")
    sys.exit(2)
open(path, "w", encoding="utf-8").write(text.replace(old, new, 1))
' "${case_dir}/${target_rel}" "$old_pat" "$new_pat"

    src_cpp="${case_dir}/tests/host_test.cpp"
    if [ "$suite" = "latebind" ]; then
        src_cpp="${case_dir}/tests/accel_latebind_test.cpp"
    fi

    bin_path="${case_dir}/bin/test_bin"
    if ! "$CXX" -std=c++17 -O1 -g -Wall -Wextra -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        "-I${case_dir}/src" \
        "-DBRING_ROOT=\"${REPO_ROOT}\"" \
        "-DACCEL_ROOT=\"${case_dir}\"" \
        "$src_cpp" -o "$bin_path" >/dev/null 2>&1; then
        printf 'CAUGHT  %-34s (compile/static_assert rejected)\n' "$name"
        pass_count=$((pass_count + 1))
        return 0
    fi

    if "$bin_path" >/dev/null 2>&1; then
        printf 'ESCAPED %-34s (plant was NOT caught!)\n' "$name" >&2
        fail_count=$((fail_count + 1))
    else
        printf 'CAUGHT  %-34s (runtime/ASan rejected)\n' "$name"
        pass_count=$((pass_count + 1))
    fi
}

run_plant "aux-killswitch-bypass" \
    "src/garnetaccel_pure.h" \
    "return !(argPresent && argValue == 0u);" \
    "return (void)argPresent, (void)argValue, true;" \
    "host"

run_plant "grnt-fallthrough-to-family" \
    "src/garnetaccel_pure.h" \
    "return kNucUnsupported;" \
    "return kNucFamily;" \
    "host"

run_plant "gate-ignore-slot-mismatch" \
    "src/garnetaccel_pure.h" \
    "return { kGateSlotDiffers, i, o, f, i };" \
    "continue;" \
    "host"

run_plant "gate-ignore-missing-terminator" \
    "src/garnetaccel_pure.h" \
    "if (ours[nslots] != 0u) {" \
    "if (false && ours[nslots] != 0u) {" \
    "host"

run_plant "gate-latebind-override-bypass" \
    "src/garnetaccel_pure.h" \
    "return { kGateOverrideOutside, i, o, f, i };" \
    "continue;" \
    "latebind"

run_plant "telem-v2-abi-guard-removed" \
    "src/garnetaccel_pure.h" \
    "ops->abi >= 6u &&" \
    "ops->abi >= 1u &&" \
    "host"

run_plant "submitter-missing-cb-allowed" \
    "src/garnetaccel_pure.h" \
    "ops->submitter_client_memory != nullptr;" \
    "true;" \
    "host"

run_plant "fb-start-aux-kill-bypass" \
    "src/garnetaccel_pure.h" \
    "if (!auxOn) return kFbStartAuxOff;" \
    "(void)auxOn;" \
    "host"

run_plant "fb-snap-index-mismatch-bypass" \
    "src/garnetaccel_pure.h" \
    "snap->index != providerIndex) {" \
    "((void)providerIndex, false)) {" \
    "host"

run_plant "plist-osbundlerequired-injected" \
    "Info.plist" \
    "<key>CFBundlePackageType</key>" \
    "<key>OSBundleRequired</key><string>Root</string><key>CFBundlePackageType</key>" \
    "host"

run_plant "metal-ops-header-drift" \
    "src/GarnetMetalOps.h" \
    "GARNET_METAL_OPS_MAGIC" \
    "GARNET_METAL_OPS_MAGIC /* drifted */" \
    "host"

printf 'plant.sh: %d caught, %d escaped\n' "$pass_count" "$fail_count"
[ "$fail_count" -eq 0 ]
