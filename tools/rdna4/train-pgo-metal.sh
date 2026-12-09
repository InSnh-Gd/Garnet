#!/bin/bash
# Apple Clang PGO training driver for GarnetMetal.bundle.
# Builds an instrumented x86_64 bundle, runs Metal draw-call, compute, and shader-compile
# workloads with LLVM_PROFILE_FILE directed into an out-of-repo scratch directory, merges
# the resulting .profraw files with Xcode's llvm-profdata, and optionally rebuilds the
# final PGO-optimized GarnetMetal.bundle.
#
# Usage:
#   train-pgo-metal.sh [--profdata-only] [--dry-run] [--skip-build] [--workload-bin PATH]... OUT_DIR
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
. "$repo/tools/rdna4/opt-metrics.sh"
dep_reject_retired

PROFDATA_ONLY=0
SKIP_BUILD=0
DRY_RUN="${GARNET_DRY_RUN:-0}"
EXTRA_WORKLOADS=()

usage() {
    printf 'Usage: train-pgo-metal.sh [--profdata-only] [--dry-run] [--skip-build] [--workload-bin PATH]... OUT_DIR\n'
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --profdata-only) PROFDATA_ONLY=1; shift ;;
        --skip-build) SKIP_BUILD=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        --workload-bin)
            [ "$#" -ge 2 ] || dep_fail "--workload-bin requires a path"
            EXTRA_WORKLOADS+=("$2")
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        --*) dep_fail "unknown option: $1" ;;
        *) break ;;
    esac
done

[ "$#" -eq 1 ] && [ -n "$1" ] || dep_fail 'usage: train-pgo-metal.sh [--profdata-only] [--dry-run] [--skip-build] [--workload-bin PATH]... OUT_DIR'
OUT="$1"

find_apple_llvm_profdata() {
    if [ -n "${GARNET_APPLE_LLVM_PROFDATA_OVERRIDE:-}" ]; then
        [ -x "$GARNET_APPLE_LLVM_PROFDATA_OVERRIDE" ] || dep_fail \
            "GARNET_APPLE_LLVM_PROFDATA_OVERRIDE is not executable: $GARNET_APPLE_LLVM_PROFDATA_OVERRIDE"
        printf '%s\n' "$GARNET_APPLE_LLVM_PROFDATA_OVERRIDE"
        return 0
    fi
    if command -v xcrun >/dev/null 2>&1; then
        local tool
        tool=$(xcrun --find llvm-profdata 2>/dev/null || true)
        if [ -n "$tool" ] && [ -x "$tool" ]; then
            printf '%s\n' "$tool"
            return 0
        fi
    fi
    dep_fail "Apple Clang llvm-profdata not found via xcrun --find llvm-profdata (install Xcode Command Line Tools)"
}

OUT=$(dep_output "${OUT:?output directory required}" "$repo")
PGO_DIR="${GARNET_METAL_PGO_DIR:-$OUT/pgo}"
PGO_DIR=$(dep_output "$PGO_DIR" "$repo")
LLVM_PROFDATA=$(find_apple_llvm_profdata)

# Collect default training workloads if present in GARNET_TOOLS_DIR or standard locations.
WORKLOADS=()
if [ "${#EXTRA_WORKLOADS[@]}" -gt 0 ]; then
    for wb in "${EXTRA_WORKLOADS[@]}"; do
        WORKLOADS+=("$wb")
    done
fi
if [ -n "${GARNET_TOOLS_DIR:-}" ] && [ -d "${GARNET_TOOLS_DIR}" ]; then
    for name in mtlprobe-direct garnet_perf_bench test-metal4-gemm garnettest; do
        if [ -x "${GARNET_TOOLS_DIR}/${name}" ]; then
            WORKLOADS+=("${GARNET_TOOLS_DIR}/${name}")
        fi
    done
fi

if [ "$DRY_RUN" = "1" ]; then
    printf 'DRY_RUN=1\n'
    printf 'PGO_DIR=%s\n' "$PGO_DIR"
    printf 'LLVM_PROFDATA=%s\n' "$LLVM_PROFDATA"
    printf 'PROFDATA_OUT=%s/garnet-metal.profdata\n' "$PGO_DIR"
    printf 'PROFDATA_ONLY=%s\n' "$PROFDATA_ONLY"
    printf 'SKIP_BUILD=%s\n' "$SKIP_BUILD"
    printf 'WORKLOAD_COUNT=%s\n' "${#WORKLOADS[@]}"
    exit 0
fi

[ "$(uname -s)" = Darwin ] || dep_fail 'train-pgo-metal.sh requires macOS (Darwin) with Metal runtime'

rm -rf "$PGO_DIR/profraw" "$PGO_DIR/garnet-metal.profdata"
mkdir -p "$OUT" "$PGO_DIR/profraw"

# 1. Build instrumented GarnetMetal.bundle unless --skip-build was requested.
if [ "$SKIP_BUILD" != "1" ]; then
    GARNET_OPT_BASELINE=0 \
    GARNET_METAL_PGO=generate \
    GARNET_METAL_PGO_DIR="$PGO_DIR" \
    GARNET_METAL_OUT="$OUT/pgo-gen" \
        bash "$repo/src/garnet-metal/build.sh" >&2
fi

# 2. Discover fallback Metal workloads if none were supplied explicitly.
if [ "${#WORKLOADS[@]}" -eq 0 ]; then
    for candidate in \
        "$OUT/tools/mtlprobe-direct" \
        "$OUT/tools/garnet_perf_bench" \
        "$OUT/tools/test-metal4-gemm" \
        "$OUT/tools/garnettest" \
        "/usr/local/bin/mtlprobe-direct" \
        "/usr/local/bin/garnet_perf_bench" \
        "/usr/local/bin/garnettest"; do
        if [ -x "$candidate" ]; then
            WORKLOADS+=("$candidate")
        fi
    done
fi

[ "${#WORKLOADS[@]}" -gt 0 ] || dep_fail \
    "no executable Metal training workloads found (pass --workload-bin PATH or set GARNET_TOOLS_DIR containing mtlprobe-direct / garnet_perf_bench / test-metal4-gemm)"

# 3. Execute training workloads with LLVM_PROFILE_FILE writing into PGO_DIR/profraw/.
PROFRAW_PATTERN="$PGO_DIR/profraw/metal-%p-%m.profraw"
ran=0
for wb in "${WORKLOADS[@]}"; do
    [ -x "$wb" ] || dep_fail "training workload not executable: $wb"
    printf '[pgo-metal] running workload: %s\n' "$wb" >&2
    LLVM_PROFILE_FILE="$PROFRAW_PATTERN" "$wb" >&2 || dep_fail "training workload failed: $wb"
    ran=$((ran + 1))
done
[ "$ran" -gt 0 ] || dep_fail 'no Metal training workloads ran'

shopt -s nullglob
profraws=("$PGO_DIR/profraw"/*.profraw)
shopt -u nullglob
[ "${#profraws[@]}" -gt 0 ] || dep_fail \
    "no .profraw files produced under $PGO_DIR/profraw (ensure workloads loaded the instrumented GarnetMetal.bundle)"

# 4. Merge profiles with Apple Clang llvm-profdata.
"$LLVM_PROFDATA" merge -sparse -o "$PGO_DIR/garnet-metal.profdata" "${profraws[@]}" >&2
[ -s "$PGO_DIR/garnet-metal.profdata" ] || dep_fail "failed to produce non-empty $PGO_DIR/garnet-metal.profdata"
printf '[opt-metrics] target=garnet-metal.profdata profraw_count=%s bytes=%s\n' \
    "${#profraws[@]}" "$(wc -c < "$PGO_DIR/garnet-metal.profdata" | tr -d ' ')" >&2

if [ "$PROFDATA_ONLY" = "1" ]; then
    printf '%s\n' "$PGO_DIR/garnet-metal.profdata"
    exit 0
fi

# 5. Build final PGO-optimized GarnetMetal.bundle.
GARNET_OPT_BASELINE=0 \
GARNET_METAL_PGO=use \
GARNET_METAL_PGO_DIR="$PGO_DIR" \
GARNET_METAL_OUT="$OUT/pgo-use" \
    bash "$repo/src/garnet-metal/build.sh" >&2
printf '%s\n' "$OUT/pgo-use/GarnetMetal.bundle"
