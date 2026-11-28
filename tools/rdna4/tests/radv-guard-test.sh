#!/bin/bash
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../.." && pwd -P)
guard="$repo/tools/rdna4/radv-guard.sh"
work=$(mktemp -d "${TMPDIR:-/tmp}/radv-guard-test.XXXXXX")
trap 'rm -rf "$work"' EXIT
lib="$work/libvulkan_radeon.dylib"
case $(uname -s) in
    Darwin) shared=(-dynamiclib -arch x86_64) ;;
    *) shared=(-shared -fPIC) ;;
esac
cat > "$work/exports.c" <<'C'
#ifndef SERVICE
#define SERVICE "GarnetDriver"
#endif
const char *radv_darwin_set_service_class(void) { return SERVICE; }
void radv_darwin_get_argument_limits_v1(void) {}
void radv_darwin_buffer_copy(void) {}
void radv_darwin_buffer_fill(void) {}
#ifndef OMIT_WAIT
void radv_darwin_buffer_wait(void) {}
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
    printf 'schema=garnet-dep-rev-v1\ndep=mesa\ncommit=%s\ndirty=%s\n' "$1" "$2" > "$lib.garnet-rev"
}

pin=$(sed -n 's/^MESA_COMMIT=//p' "$repo/deps/deps.lock")
build
reject 'freshness'
stamp "$pin" 0
verify
stamp "$pin" 1
reject 'freshness'
stamp 0000000000000000000000000000000000000000 0
reject 'freshness'
GARNET_ALLOW_STALE_RADV=1 verify 2> "$work/output"
grep -F 'WARNING' "$work/output" >/dev/null

stamp "$pin" 0
build -DOMIT_WAIT
GARNET_ALLOW_STALE_RADV=1 reject 'radv_darwin_buffer_wait'
build '-DSERVICE="other"'
GARNET_ALLOW_STALE_RADV=1 reject 'GarnetDriver'
build '-DSERVICE="GarnetDriver RDNA4Bringup"'
GARNET_ALLOW_STALE_RADV=1 reject 'retired'
printf 'radv-guard-test: 8 checks passed\n'
