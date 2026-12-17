#!/bin/bash
# Build the x86_64 ABI v4 translator (pure-Rust metal2vulkan, zero LLVM/GPUCompiler).
# Prints the dylib path.
#
# Optimization env vars:
#   GARNET_OPT_BASELINE=0|1       Disable x86-64-v3, LTO, and PGO for A/B baseline builds.
#   GARNET_LTO_MODE=thin|fat|off  Default: thin (fat auto-capped to thin if host RAM < 24 GiB).
#   GARNET_PGO=off|generate|use   Default: off. Requires GARNET_PGO_DIR when generate|use.
#   GARNET_PGO_DIR=<dir>          Directory holding profraw/ and xlate.profdata (outside repo).
#   GARNET_DRY_RUN=0|1            Validate config/flags and print resolved build env without compiling.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
. "$repo/tools/rdna4/opt-metrics.sh"
dep_reject_retired
case "$#" in
    1) SRC=${GARNET_M2V_SRC:?set GARNET_M2V_SRC}; OUT=$1 ;;
    2) SRC=$1; OUT=$2 ;;
    *) dep_fail 'usage: build-xlate.sh [M2V_SRC] OUT_DIR' ;;
esac

DRY_RUN="${GARNET_DRY_RUN:-0}"
BASELINE="${GARNET_OPT_BASELINE:-0}"
LTO_MODE=$(garnet_opt_resolve_lto_mode "${GARNET_LTO_MODE:-thin}")
PGO_MODE="${GARNET_PGO:-off}"
if [ "$BASELINE" = "1" ]; then
    PGO_MODE="off"
fi
case "$PGO_MODE" in
    off|generate|use) ;;
    *) dep_fail "invalid GARNET_PGO=$PGO_MODE (expected off|generate|use)" ;;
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

PGO_DIR=""
PROFDATA_FILE=""
if [ "$PGO_MODE" != "off" ]; then
    [ -n "${GARNET_PGO_DIR:-}" ] || dep_fail "GARNET_PGO=$PGO_MODE requires GARNET_PGO_DIR"
    PGO_DIR=$(dep_output "$GARNET_PGO_DIR" "$repo")
    # Ensure rustc-matched llvm-tools is installed for both generate and use stages.
    LLVM_PROFDATA=$(find_rustc_llvm_profdata)
    if [ "$PGO_MODE" = "use" ]; then
        PROFDATA_FILE="$PGO_DIR/xlate.profdata"
        [ -s "$PROFDATA_FILE" ] || dep_fail \
            "GARNET_PGO=use requires non-empty $PROFDATA_FILE (run tools/rdna4/train-pgo-xlate.sh first)"
    fi
fi

# Target-scoped rustflags only (never global RUSTFLAGS, which would also affect build scripts/proc-macros).
# -dead_strip_dylibs drops unused Rust std transitive dylibs (e.g. libiconv.2.dylib) so xlate-guard stays strict.
TARGET_RUSTFLAGS="-C link-arg=-Wl,-dead_strip -C link-arg=-Wl,-dead_strip_dylibs"
if [ "$BASELINE" != "1" ]; then
    TARGET_RUSTFLAGS="-C target-cpu=x86-64-v3 ${TARGET_RUSTFLAGS}"
fi
if [ "$PGO_MODE" = "generate" ]; then
    TARGET_RUSTFLAGS="${TARGET_RUSTFLAGS} -C profile-generate=${PGO_DIR}/profraw"
elif [ "$PGO_MODE" = "use" ]; then
    TARGET_RUSTFLAGS="${TARGET_RUSTFLAGS} -C profile-use=${PROFDATA_FILE} -C llvm-args=-pgo-warn-missing-function"
fi

CARGO_LTO="$LTO_MODE"
CARGO_CGU=""
# Keep multi-CGU backend parallelism for ThinLTO; serialize to CGU=1 only for release Fat LTO.
if [ "$BASELINE" != "1" ] && [ "$LTO_MODE" = "fat" ]; then
    CARGO_CGU="1"
fi
# Always preserve panic=unwind to protect C FFI catch_unwind boundaries.
CARGO_PANIC="unwind"

if [ "$DRY_RUN" = "1" ]; then
    printf 'DRY_RUN=1\n'
    printf 'GARNET_OPT_BASELINE=%s\n' "$BASELINE"
    printf 'GARNET_LTO_MODE=%s\n' "$LTO_MODE"
    printf 'GARNET_PGO=%s\n' "$PGO_MODE"
    printf 'CARGO_TARGET_X86_64_APPLE_DARWIN_RUSTFLAGS=%s\n' "$TARGET_RUSTFLAGS"
    printf 'CARGO_PROFILE_RELEASE_LTO=%s\n' "$CARGO_LTO"
    printf 'CARGO_PROFILE_RELEASE_CODEGEN_UNITS=%s\n' "${CARGO_CGU:-default}"
    printf 'CARGO_PROFILE_RELEASE_PANIC=%s\n' "$CARGO_PANIC"
    [ -z "$PGO_DIR" ] || printf 'GARNET_PGO_DIR=%s\n' "$PGO_DIR"
    [ -z "${LLVM_PROFDATA:-}" ] || printf 'LLVM_PROFDATA=%s\n' "$LLVM_PROFDATA"
    exit 0
fi

dep_load_lock "$repo/deps/deps.lock"
SRC=$(cd "${SRC:?metal2vulkan checkout required}" && pwd -P)
dep_checkout "$SRC" "$M2V_COMMIT"
OUT=$(dep_output "${OUT:?output directory required}" "$repo")
OUT=$(dep_output "$OUT" "$SRC")
mkdir -p "$OUT"
if [ "$PGO_MODE" = "generate" ]; then
    mkdir -p "$PGO_DIR/profraw"
fi
M2VRT_CRATE="garnet-m2vrt"
M2VRT_LIB_NAME="libgarnet_m2vrt.dylib"
GUARD_ABI="m2vrt"
if [ ! -f "$SRC/crates/garnet-m2vrt/garnet_m2vrt.h" ]; then
    [ -f "$SRC/crates/garnetxlate/garnetxlate.h" ] || \
        dep_fail "garnet-m2vrt checkout required (missing crates/garnet-m2vrt/garnet_m2vrt.h under $SRC)"
    M2VRT_CRATE="garnetxlate"
    M2VRT_LIB_NAME="libgarnetxlate.dylib"
    GUARD_ABI="4"
fi
rustc_ver=$(rustc --version | awk '{print $2}')
rustc_maj=${rustc_ver%%.*}
rustc_rest=${rustc_ver#*.}
rustc_min=${rustc_rest%%.*}
if [ "${rustc_maj:-0}" -lt 1 ] || { [ "${rustc_maj:-0}" -eq 1 ] && [ "${rustc_min:-0}" -lt 98 ]; }; then
    dep_fail "metal2vulkan requires stable rustc >= 1.98 (found ${rustc_ver:-unknown})"
fi

orig_pwd=$(pwd)
cd "$SRC"
if [ -n "$CARGO_CGU" ]; then
    garnet_opt_run_timed "$M2VRT_LIB_NAME" env \
        RUSTC_WRAPPER= \
        CARGO_TARGET_DIR="$OUT/target" \
        MACOSX_DEPLOYMENT_TARGET=12.0 \
        CARGO_TARGET_X86_64_APPLE_DARWIN_RUSTFLAGS="$TARGET_RUSTFLAGS" \
        CARGO_PROFILE_RELEASE_LTO="$CARGO_LTO" \
        CARGO_PROFILE_RELEASE_CODEGEN_UNITS="$CARGO_CGU" \
        CARGO_PROFILE_RELEASE_PANIC="$CARGO_PANIC" \
        cargo build --release -p "$M2VRT_CRATE" --target x86_64-apple-darwin >&2
else
    garnet_opt_run_timed "$M2VRT_LIB_NAME" env \
        RUSTC_WRAPPER= \
        CARGO_TARGET_DIR="$OUT/target" \
        MACOSX_DEPLOYMENT_TARGET=12.0 \
        CARGO_TARGET_X86_64_APPLE_DARWIN_RUSTFLAGS="$TARGET_RUSTFLAGS" \
        CARGO_PROFILE_RELEASE_LTO="$CARGO_LTO" \
        CARGO_PROFILE_RELEASE_PANIC="$CARGO_PANIC" \
        cargo build --release -p "$M2VRT_CRATE" --target x86_64-apple-darwin >&2
fi
cd "$orig_pwd"
LIB="$OUT/target/x86_64-apple-darwin/release/$M2VRT_LIB_NAME"
[ "$(lipo -archs "$LIB")" = x86_64 ] || dep_fail "$LIB is not thin x86_64"
install_name_tool -id "@rpath/$M2VRT_LIB_NAME" "$LIB"
dep_write_rev "$LIB" metal2vulkan
bash "$repo/tools/rdna4/xlate-guard.sh" verify --abi "$GUARD_ABI" "$repo" "$LIB"
garnet_opt_report_binary "$M2VRT_LIB_NAME" "$LIB" "$LTO_MODE" "$PGO_MODE"
echo "$LIB"
