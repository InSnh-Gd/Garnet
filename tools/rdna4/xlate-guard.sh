#!/bin/bash
set -euo pipefail
export LC_ALL=C
. "$(dirname "$0")/dep-common.sh"
dep_reject_retired
abi=4
[ "$#" -ge 1 ] && [ "$1" = verify ] || dep_fail 'usage: xlate-guard.sh verify [--abi 4|5] REPO_ROOT LIB'
shift
if [ "$#" -ge 2 ] && [ "$1" = --abi ]; then
    abi=$2
    shift 2
fi
[ "$#" -eq 2 ] || dep_fail 'usage: xlate-guard.sh verify [--abi 4|5] REPO_ROOT LIB'
case "$abi" in
    4|5) ;;
    *) dep_fail "unsupported translator ABI version: $abi (ABI v3 is removed; ABI v4/v5 supported)" ;;
esac
dep_load_lock "$1/deps/deps.lock"
lib=$2
REQUIRED_SYMBOLS=(
    garnetx_abi_version
    garnetx_free
    garnetx_v4_profile_fingerprint
    garnetx_v4_inspect_air
    garnetx_v4_translate_stage
    garnetx_v4_translate_render
    garnetx_v4_specialize_spirv
    garnetx_v4_texture_word
    garnetx_v4_sampler_word
)
xlate_hdrs=("$1/src/garnet-metal/garnet_xlate_v4.h")
if [ "$abi" = 5 ] && [ -f "$1/src/garnet-metal/garnet_xlate_v5.h" ]; then
    xlate_hdrs+=("$1/src/garnet-metal/garnet_xlate_v5.h")
fi
for xlate_hdr in "${xlate_hdrs[@]}"; do
    [ -f "$xlate_hdr" ] || continue
    while IFS= read -r sym; do
        [ -n "$sym" ] || continue
        case " ${REQUIRED_SYMBOLS[*]} " in
            *" $sym "*) ;;
            *) REQUIRED_SYMBOLS+=("$sym") ;;
        esac
    done < <(
        {
            grep -oE 'dlsym\([^,]+,[[:space:]]*"garnetx_[A-Za-z0-9_]+"' "$xlate_hdr" || [ "$?" -eq 1 ]
        } | grep -oE 'garnetx_[A-Za-z0-9_]+' | sort -u
    )
done
dep_check_exports "$lib" "${REQUIRED_SYMBOLS[@]}"
case $(uname -s) in
    Darwin)
        self_id=$(otool -D "$lib" | tail -n +2 | head -n 1)
        deps=$(otool -L "$lib" | tail -n +2 | awk '{print $1}') || dep_fail "cannot inspect dynamic deps of $lib"
        while IFS= read -r dep; do
            [ -z "$dep" ] && continue
            [ "$dep" = "$self_id" ] && continue
            case "$dep" in
                /usr/lib/libSystem.B.dylib) ;;
                *LLVM*|*GPUCompiler*) dep_fail "forbidden LLVM/GPUCompiler dependency in ABI v4 $lib: $dep" ;;
                *) dep_fail "unexpected dynamic dependency in ABI v4 $lib (must link only libSystem.B.dylib): $dep" ;;
            esac
        done <<< "$deps"
        ;;
    Linux)
        if command -v readelf >/dev/null 2>&1; then
            if readelf -d "$lib" 2>/dev/null | grep -E 'NEEDED.*(LLVM|GPUCompiler)' >/dev/null; then
                dep_fail "forbidden LLVM/GPUCompiler dependency in ABI v4 $lib"
            fi
        fi
        ;;
esac
dep_verify_rev "$lib" metal2vulkan "$M2V_COMMIT" GARNET_ALLOW_STALE_XLATE
