#!/usr/bin/env bash
# Build and run the Vulkan 1.4 vkd3d Ray-Regeneration / CoopMat2 readiness test.
# Default (--offline): compiles with ASan+UBSan (-Wall -Wextra -Werror) and runs
# --offline-selftest (no GPU required). Pass --live [ICD_PATH] on macOS RX 9060 XT.
set -euo pipefail

test_dir=$(cd "$(dirname "$0")" && pwd)
mode="offline"
icd_path=""
out_dir=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --offline)
            mode="offline"
            shift
            ;;
        --live)
            mode="live"
            shift
            if [[ $# -gt 0 && "$1" != --* ]]; then
                icd_path="$1"
                shift
            fi
            ;;
        --out)
            out_dir="${2:?--out requires a directory}"
            shift 2
            ;;
        --help|-h)
            printf 'Usage: bash tests/radv/test-vkd3d-rayregen-readiness.sh [--offline | --live [ICD_PATH]] [--out DIR]\n'
            exit 0
            ;;
        *)
            printf 'Unknown argument: %s\n' "$1" >&2
            exit 2
            ;;
    esac
done

out_dir=${out_dir:-"${TMPDIR:-/tmp}/garnet-vkd3d-rayregen-readiness"}
mkdir -p "$out_dir"
out_dir=$(cd "$out_dir" && pwd)

cc=${CC:-clang}
bin="$out_dir/vkd3d-rayregen-readiness-test"

cflags=(-std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined
        -fno-sanitize-recover=all -fno-omit-frame-pointer)
if [[ -n "${VK_INCLUDE:-}" ]]; then
    cflags+=("-I$VK_INCLUDE")
fi

ldlibs=()
if [[ $(uname -s) == Linux ]]; then
    ldlibs+=(-ldl)
fi

"$cc" "${cflags[@]}" "$test_dir/vkd3d_rayregen_readiness_test.c" "${ldlibs[@]}" -o "$bin"

if [[ $(uname -s) == Darwin ]]; then
    export ASAN_OPTIONS=detect_leaks=0:halt_on_error=1
else
    export ASAN_OPTIONS=detect_leaks=1:halt_on_error=1
fi
export UBSAN_OPTIONS=halt_on_error=1

if [[ "$mode" == "offline" ]]; then
    "$bin" --offline-selftest
else
    if [[ -n "$icd_path" ]]; then
        "$bin" --icd "$icd_path"
    else
        "$bin"
    fi
fi
