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
void garnetx_v4_profile_fingerprint(void) {}
void garnetx_v4_inspect_air(void) {}
void garnetx_v4_translate_stage(void) {}
void garnetx_v4_translate_matmul2d(void) {}
void garnetx_v4_translate_render(void) {}
void garnetx_v4_translate_render_linked(void) {}
void garnetx_v4_specialize_spirv(void) {}
void garnetx_v4_texture_word(void) {}
void garnetx_v4_bicubic_texels(void) {}
void garnetx_v4_int_channels(void) {}
#ifndef OMIT_SAMPLER_WORD
void garnetx_v4_sampler_word(void) {}
#endif
void garnetx_v4_rt_pipeline_profile(void) {}
void garnetx_v4_lower_rt_raygen(void) {}
void garnetx_v4_lower_rt_stage(void) {}
#ifndef OMIT_MODULE_CREATE
void garnetx_v4_module_create(void) {}
#endif
void garnetx_v4_module_destroy(void) {}
void garnetx_v4_translate_stage_modules(void) {}
void garnetx_v4_translate_render_modules(void) {}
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
bash "$guard" verify --abi 4 "$repo" "$lib"
if bash "$guard" verify --abi 3 "$repo" "$lib" > "$work/output" 2>&1; then
    printf 'expected failure: --abi 3 rejected\n' >&2; exit 1
fi
grep -F 'ABI v3 is removed' "$work/output" >/dev/null || { cat "$work/output" >&2; exit 1; }
stamp mesa "$pin" 0
reject 'freshness'
stamp metal2vulkan 0000000000000000000000000000000000000000 0
reject 'freshness'
GARNET_ALLOW_STALE_XLATE=1 verify 2> "$work/output"
grep -F 'WARNING' "$work/output" >/dev/null

stamp metal2vulkan "$pin" 0
RDNA4_ALLOW_STALE_XLATE=1 reject 'use GARNET_ALLOW_STALE_XLATE'
build -DOMIT_SAMPLER_WORD
GARNET_ALLOW_STALE_XLATE=1 reject 'garnetx_v4_sampler_word'
build -DOMIT_MODULE_CREATE
GARNET_ALLOW_STALE_XLATE=1 reject 'garnetx_v4_module_create'

# Synthetic header checks dynamic dlsym derivation.
synth="$work/synth"
mkdir -p "$synth/deps" "$synth/src/garnet-metal"
cp "$repo/deps/deps.lock" "$synth/deps/deps.lock"
cat > "$synth/src/garnet-metal/garnet_xlate_v4.h" <<'H'
static inline void load_custom(void *h) {
    void *fn = dlsym(h, "garnetx_v4_custom_probe");
    (void)fn;
}
H
build
stamp metal2vulkan "$pin" 0
if bash "$guard" verify "$synth" "$lib" > "$work/output" 2>&1; then
    printf 'expected failure: garnetx_v4_custom_probe\n' >&2; exit 1
fi
grep -F 'garnetx_v4_custom_probe' "$work/output" >/dev/null || { cat "$work/output" >&2; exit 1; }
cat >> "$work/exports.c" <<'C'
void garnetx_v4_custom_probe(void) {}
C
build
bash "$guard" verify "$synth" "$lib"

# Legacy v3-only dylib must fail verification (missing ABI v4 exports).
cat > "$work/exports_v3.c" <<'C'
void garnetx_abi_version(void) {}
void garnetx_free(void) {}
void garnetx_translate(void) {}
void garnetx_translate_stage3(void) {}
C
"${CC:-clang}" "${shared[@]}" "$work/exports_v3.c" -o "$lib"
stamp metal2vulkan "$pin" 0
reject 'garnetx_v4_profile_fingerprint'
printf 'xlate-guard-test: 13 checks passed\n'
