#!/bin/bash
# Offline zero-GPU PGO training driver for libgarnetxlate.dylib.
# Uses rustc's own sysroot llvm-profdata (rustup component add llvm-tools) and never
# Apple Xcode CLT xcrun llvm-profdata. Generated .profraw/.profdata stay under OUT_DIR
# (outside the repository) and are never tracked.
#
# Usage:
#   train-pgo-xlate.sh [--profdata-only] [--dry-run] [M2V_SRC] OUT_DIR [CORPUS_DIR]
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
. "$repo/tools/rdna4/opt-metrics.sh"
dep_reject_retired

PROFDATA_ONLY=0
DRY_RUN="${GARNET_DRY_RUN:-0}"
while [ "$#" -gt 0 ]; do
    case "$1" in
        --profdata-only) PROFDATA_ONLY=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        --help)
            printf 'Usage: train-pgo-xlate.sh [--profdata-only] [--dry-run] [M2V_SRC] OUT_DIR [CORPUS_DIR]\n'
            exit 0 ;;
        --*) dep_fail "unknown option: $1" ;;
        *) break ;;
    esac
done

case "$#" in
    1) SRC=${GARNET_M2V_SRC:?set GARNET_M2V_SRC}; OUT=$1; CORPUS_DIR=${GARNET_PGO_CORPUS_DIR:-} ;;
    2)
        if [ -n "${GARNET_M2V_SRC:-}" ] && [ ! -f "$1/crates/garnetxlate/garnetxlate.h" ] && [ -d "$2" ]; then
            SRC="$GARNET_M2V_SRC"; OUT=$1; CORPUS_DIR=$2
        else
            SRC=$1; OUT=$2; CORPUS_DIR=${GARNET_PGO_CORPUS_DIR:-}
        fi
        ;;
    3) SRC=$1; OUT=$2; CORPUS_DIR=$3 ;;
    *) dep_fail 'usage: train-pgo-xlate.sh [--profdata-only] [--dry-run] [M2V_SRC] OUT_DIR [CORPUS_DIR]' ;;
esac

find_rustc_llvm_profdata() {
    local sysroot candidate=""
    if [ -n "${GARNET_RUSTC_SYSROOT_OVERRIDE:-}" ]; then
        sysroot="$GARNET_RUSTC_SYSROOT_OVERRIDE"
    else
        command -v rustc >/dev/null 2>&1 || dep_fail 'rustc not found in PATH'
        sysroot=$(rustc --print sysroot)
    fi
    for p in "$sysroot"/lib/rustlib/*/bin/llvm-profdata; do
        if [ -x "$p" ]; then
            candidate="$p"
            break
        fi
    done
    [ -n "$candidate" ] || dep_fail \
        "rustc-matched llvm-profdata not found under $sysroot/lib/rustlib/*/bin (run: rustup component add llvm-tools; never use Xcode CLT xcrun llvm-profdata)"
    printf '%s\n' "$candidate"
}

OUT=$(dep_output "${OUT:?output directory required}" "$repo")
PGO_DIR="${GARNET_PGO_DIR:-$OUT/pgo}"
PGO_DIR=$(dep_output "$PGO_DIR" "$repo")
LLVM_PROFDATA=$(find_rustc_llvm_profdata)

if [ -n "$CORPUS_DIR" ]; then
    [ -d "$CORPUS_DIR" ] || dep_fail "CORPUS_DIR not found: $CORPUS_DIR"
    CORPUS_DIR=$(cd "$CORPUS_DIR" && pwd -P)
fi

if [ "$DRY_RUN" = "1" ]; then
    printf 'DRY_RUN=1\n'
    printf 'PGO_DIR=%s\n' "$PGO_DIR"
    printf 'LLVM_PROFDATA=%s\n' "$LLVM_PROFDATA"
    printf 'PROFDATA_OUT=%s/xlate.profdata\n' "$PGO_DIR"
    printf 'PROFDATA_ONLY=%s\n' "$PROFDATA_ONLY"
    [ -z "$CORPUS_DIR" ] || printf 'CORPUS_DIR=%s\n' "$CORPUS_DIR"
    exit 0
fi

dep_load_lock "$repo/deps/deps.lock"
SRC=$(cd "${SRC:?metal2vulkan checkout required}" && pwd -P)
dep_checkout "$SRC" "$M2V_COMMIT"
OUT=$(dep_output "$OUT" "$SRC")
PGO_DIR=$(dep_output "$PGO_DIR" "$SRC")

rm -rf "$PGO_DIR/profraw" "$PGO_DIR/xlate.profdata"
mkdir -p "$OUT" "$PGO_DIR/profraw"

# 1. Build instrumented libgarnetxlate.dylib.
GEN_LIB=$(GARNET_OPT_BASELINE=0 GARNET_PGO=generate GARNET_PGO_DIR="$PGO_DIR" \
    bash "$repo/tools/rdna4/build-xlate.sh" "$SRC" "$OUT/pgo-gen")

# 2. Run offline zero-GPU AIR translation training workload.
# Exercise metal2vulkan's built-in Rust translator tests against the instrumented profile
# plus any supplied real AIR/metallib shader corpus via the translator CLI if present.
PROFRAW_PATTERN="$PGO_DIR/profraw/xlate-%p-%m.profraw"
(
    cd "$SRC"
    RUSTC_WRAPPER= \
    CARGO_TARGET_DIR="$OUT/pgo-gen/target" \
    MACOSX_DEPLOYMENT_TARGET=12.0 \
    CARGO_TARGET_X86_64_APPLE_DARWIN_RUSTFLAGS="-C target-cpu=x86-64-v3 -C profile-generate=$PGO_DIR/profraw" \
    CARGO_PROFILE_RELEASE_LTO=thin \
    CARGO_PROFILE_RELEASE_PANIC=unwind \
    LLVM_PROFILE_FILE="$PROFRAW_PATTERN" \
        cargo test --release -p garnetxlate --target x86_64-apple-darwin >&2
)

if [ -n "$CORPUS_DIR" ] && [ -n "${GARNET_XLATE_CLI:-}" ] && [ -x "${GARNET_XLATE_CLI}" ]; then
    find "$CORPUS_DIR" -type f \( -name '*.air' -o -name '*.metallib' -o -name '*.bc' \) -print | \
    while IFS= read -r shader; do
        LLVM_PROFILE_FILE="$PROFRAW_PATTERN" "$GARNET_XLATE_CLI" "$shader" >/dev/null 2>&1 || true
    done
fi

shopt -s nullglob
profraws=("$PGO_DIR/profraw"/*.profraw)
shopt -u nullglob
[ "${#profraws[@]}" -gt 0 ] || dep_fail "no .profraw files produced under $PGO_DIR/profraw"

# 3. Merge profiles with rustc-matched llvm-profdata (never Xcode CLT).
"$LLVM_PROFDATA" merge -o "$PGO_DIR/xlate.profdata" "${profraws[@]}" >&2
[ -s "$PGO_DIR/xlate.profdata" ] || dep_fail "failed to produce non-empty $PGO_DIR/xlate.profdata"
printf '[opt-metrics] target=xlate.profdata profraw_count=%s bytes=%s\n' \
    "${#profraws[@]}" "$(wc -c < "$PGO_DIR/xlate.profdata" | tr -d ' ')" >&2

if [ "$PROFDATA_ONLY" = "1" ]; then
    printf '%s\n' "$PGO_DIR/xlate.profdata"
    exit 0
fi

# 4. Build final PGO-optimized libgarnetxlate.dylib.
GARNET_OPT_BASELINE=0 GARNET_PGO=use GARNET_PGO_DIR="$PGO_DIR" \
    bash "$repo/tools/rdna4/build-xlate.sh" "$SRC" "$OUT/pgo-use"
