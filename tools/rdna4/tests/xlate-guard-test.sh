#!/bin/bash
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../.." && pwd -P)
guard="$repo/tools/rdna4/xlate-guard.sh"
work=$(mktemp -d "${TMPDIR:-/tmp}/xlate-guard-test.XXXXXX")
trap 'rm -rf "$work"' EXIT
lib="$work/libgarnetxlate.dylib"
case $(uname -s) in
    Darwin) shared=(-dynamiclib -arch x86_64) ;;
    *) shared=(-shared -fPIC) ;;
esac
cat > "$work/exports.c" <<'C'
void garnetx_abi_version(void) {}
void garnetx_free(void) {}
void garnetx_translate(void) {}
void garnetx_translate_linked(void) {}
void garnetx_lower_argument_resources(void) {}
void garnetx_translate_with_capabilities(void) {}
void garnetx_translate_linked_with_capabilities(void) {}
void garnetx_lower_argument_resources_with_capabilities(void) {}
void garnetx_lower_icb_stage(void) {}
void garnetx_detect_stage(void) {}
void garnetx_list_exported_symbols(void) {}
void garnetx_translate_linked_libraries(void) {}
#ifndef OMIT_STAGE3
void garnetx_translate_stage3(void) {}
#endif
C
build() { "${CC:-clang}" "${shared[@]}" "$@" "$work/exports.c" -o "$lib"; }
verify() { bash "$guard" verify "$repo" "$lib"; }
reject() {
    if verify > "$work/output" 2>&1; then
        printf 'expected failure: %s\n' "$1" >&2; exit 1
    fi
    grep -F "$1" "$work/output" >/dev/null || { cat "$work/output" >&2; exit 1; }
}
stamp() {
    printf 'schema=garnet-dep-rev-v1\ndep=%s\ncommit=%s\ndirty=%s\n' "$@" > "$lib.garnet-rev"
}

pin=$(sed -n 's/^M2V_COMMIT=//p' "$repo/deps/deps.lock")
build
reject 'freshness'
stamp metal2vulkan "$pin" 0
verify
stamp mesa "$pin" 0
reject 'freshness'
stamp metal2vulkan 0000000000000000000000000000000000000000 0
reject 'freshness'
GARNET_ALLOW_STALE_XLATE=1 verify 2> "$work/output"
grep -F 'WARNING' "$work/output" >/dev/null

stamp metal2vulkan "$pin" 0
RDNA4_ALLOW_STALE_XLATE=1 reject 'use GARNET_ALLOW_STALE_XLATE'
build -DOMIT_STAGE3
GARNET_ALLOW_STALE_XLATE=1 reject 'garnetx_translate_stage3'
printf 'xlate-guard-test: 7 checks passed\n'
