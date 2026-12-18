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
#ifndef OMIT_PM4
void radv_darwin_export_compute_pm4_v1(void) {}
#endif
void radv_darwin_export_gfx3d_pm4_v1(void) {}
void radv_darwin_export_surface_pm4_v1(void) {}
void radv_darwin_export_timeline_syncobj_v1(void) {}
void radv_darwin_import_timeline_syncobj_v1(void) {}
#ifndef OMIT_VRAM_V1
void radv_darwin_import_vram_bo(void) {}
#endif
#ifdef INCLUDE_VRAM_V2
void radv_darwin_import_vram_bo_v2(void) {}
#endif
void radv_darwin_internal_get_instance_proc_addr(void) {}
void radv_darwin_rdna4n_call(void) {}
void radv_darwin_rdna4n_get_conn(void) {}
void radv_darwin_submit_compute_pm4_v1(void) {}
void radv_darwin_wait_seqno_v1(void) {}
#ifdef SHADOW_BO_STRING
const char *shadow_bo_leak(void) { return "import_shadow_bo"; }
#endif
#ifdef SHADOW_AC_STRING
const char *shadow_ac_leak(void) { return "ac_darwin_shadow"; }
#endif
#ifdef SCANOUT_STRING
const char *scanout_leak(void) { return "radv_darwin_scanout_present"; }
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
build -DOMIT_PM4
GARNET_ALLOW_STALE_RADV=1 reject 'radv_darwin_export_compute_pm4_v1'
# Optional v2 symbol may be present or absent, while required v1 must stay enforced.
build -DINCLUDE_VRAM_V2
verify
build -DOMIT_VRAM_V1
GARNET_ALLOW_STALE_RADV=1 reject 'radv_darwin_import_vram_bo'
build -DOMIT_VRAM_V1 -DINCLUDE_VRAM_V2
GARNET_ALLOW_STALE_RADV=1 reject 'radv_darwin_import_vram_bo'
build '-DSERVICE="other"'
GARNET_ALLOW_STALE_RADV=1 reject 'GarnetDriver'
build '-DSERVICE="GarnetDriver RDNA4Bringup"'
GARNET_ALLOW_STALE_RADV=1 reject 'retired'
build -DSHADOW_BO_STRING
GARNET_ALLOW_STALE_RADV=1 reject 'retired'
build -DSHADOW_AC_STRING
GARNET_ALLOW_STALE_RADV=1 reject 'retired'
build -DSCANOUT_STRING
GARNET_ALLOW_STALE_RADV=1 reject 'retired'

# Synthetic consumer repo checks dynamic derivation and tests/ exclusion.
synth="$work/synth"
mkdir -p "$synth/deps" "$synth/src/garnet-metal" "$synth/src/garnet-vt/tests"
cp "$repo/deps/deps.lock" "$synth/deps/deps.lock"
cat > "$synth/src/garnet-metal/consumer.m" <<'M'
void *load(void *h) { return dlsym(h, "radv_darwin_custom_probe_v1"); }
M
cat > "$synth/src/garnet-vt/tests/ignored.c" <<'C'
void *load_test(void *h) { return dlsym(h, "radv_darwin_tests_ignored_v1"); }
C
build
stamp "$pin" 0
if bash "$guard" verify "$synth" "$lib" > "$work/output" 2>&1; then
    printf 'expected failure: radv_darwin_custom_probe_v1\n' >&2; exit 1
fi
grep -F 'radv_darwin_custom_probe_v1' "$work/output" >/dev/null || { cat "$work/output" >&2; exit 1; }
cat >> "$work/exports.c" <<'C'
void radv_darwin_custom_probe_v1(void) {}
C
build
bash "$guard" verify "$synth" "$lib"
printf 'radv-guard-test: 17 checks passed\n'
