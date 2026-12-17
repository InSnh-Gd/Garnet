#!/bin/bash
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../.." && pwd -P)
guard="$repo/tools/rdna4/m2vrt-guard.sh"
work=$(mktemp -d "${TMPDIR:-/tmp}/m2vrt-guard-test.XXXXXX")
trap 'rm -rf "$work"' EXIT
lib="$work/libgarnet_m2vrt.dylib"
case $(uname -s) in
    Darwin) shared=(-dynamiclib -arch x86_64) ;;
    *) shared=(-shared -fPIC) ;;
esac

# Generate stub exports covering every pure gm2vrt_* symbol loaded by GarnetMetal.
{
    {
        grep -oE '"gm2vrt_[A-Za-z0-9_]+"' "$repo/src/garnet-metal/garnet_m2vrt_loader.h" | tr -d '"'
        grep -oE '"gm2vrt_[A-Za-z0-9_]+"' "$repo/src/garnet-metal/garnet_m2vrt_bind.h" | tr -d '"'
    } | sort -u | \
    while IFS= read -r sym; do
        if [ "$sym" = "gm2vrt_compute_plan_threads" ]; then
            printf '#ifndef OMIT_COMPUTE_PLAN\nvoid %s(void) {}\n#endif\n' "$sym"
        elif [ "$sym" = "gm2vrt_shader_translate_render" ]; then
            printf '#ifndef OMIT_TRANSLATE_RENDER\nvoid %s(void) {}\n#endif\n' "$sym"
        elif [ "$sym" = "gm2vrt_pipeline_compile_render" ]; then
            printf '#ifndef OMIT_PIPELINE_RENDER\nvoid %s(void) {}\n#endif\n' "$sym"
        else
            printf 'void %s(void) {}\n' "$sym"
        fi
    done
    cat <<'C'
#ifdef INCLUDE_RETIRED_GARNETX
void garnetx_abi_version(void) {}
#endif
#ifdef INCLUDE_RETIRED_GARNETX_V4
void garnetx_v4_translate_stage(void) {}
#endif
C
} > "$work/exports.c"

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
bash "$guard" verify --abi m2vrt "$repo" "$lib"
for retired_abi in 3 4 5; do
    if bash "$guard" verify --abi "$retired_abi" "$repo" "$lib" > "$work/output" 2>&1; then
        printf 'expected failure: --abi %s rejected\n' "$retired_abi" >&2; exit 1
    fi
    grep -F 'legacy xlate ABI v3/v4/v5 is removed' "$work/output" >/dev/null || { cat "$work/output" >&2; exit 1; }
done
stamp mesa "$pin" 0
reject 'freshness'
stamp metal2vulkan 0000000000000000000000000000000000000000 0
reject 'freshness'
GARNET_ALLOW_STALE_XLATE=1 verify 2> "$work/output"
grep -F 'WARNING' "$work/output" >/dev/null
GARNET_ALLOW_STALE_M2VRT=1 verify 2> "$work/output"
grep -F 'WARNING' "$work/output" >/dev/null

stamp metal2vulkan "$pin" 0
RDNA4_ALLOW_STALE_XLATE=1 reject 'use GARNET_ALLOW_STALE_XLATE'
build -DOMIT_COMPUTE_PLAN
GARNET_ALLOW_STALE_XLATE=1 reject 'gm2vrt_compute_plan_threads'
build -DOMIT_TRANSLATE_RENDER
GARNET_ALLOW_STALE_XLATE=1 reject 'gm2vrt_shader_translate_render'
build -DOMIT_PIPELINE_RENDER
GARNET_ALLOW_STALE_XLATE=1 reject 'gm2vrt_pipeline_compile_render'

# Forbidden retired garnetx_* exports must fail closed even when all gm2vrt_* symbols exist.
build -DINCLUDE_RETIRED_GARNETX
reject 'forbidden retired garnetx_* export(s)'
build -DINCLUDE_RETIRED_GARNETX_V4
reject 'forbidden retired garnetx_* export(s)'

# Synthetic header checks dynamic dlsym derivation for m2vrt.
synth="$work/synth"
mkdir -p "$synth/deps" "$synth/src/garnet-metal"
cp "$repo/deps/deps.lock" "$synth/deps/deps.lock"
cat > "$synth/src/garnet-metal/garnet_m2vrt_loader.h" <<'H'
static inline void load_custom(void *h) {
    void *fn = dlsym(h, "gm2vrt_custom_probe");
    (void)fn;
}
H
build
stamp metal2vulkan "$pin" 0
if bash "$guard" verify "$synth" "$lib" > "$work/output" 2>&1; then
    printf 'expected failure: gm2vrt_custom_probe\n' >&2; exit 1
fi
grep -F 'gm2vrt_custom_probe' "$work/output" >/dev/null || { cat "$work/output" >&2; exit 1; }
cat >> "$work/exports.c" <<'C'
void gm2vrt_custom_probe(void) {}
C
build
bash "$guard" verify "$synth" "$lib"

# Legacy garnetx_*-only dylib must fail verification (missing gm2vrt exports).
cat > "$work/exports_legacy.c" <<'C'
void garnetx_abi_version(void) {}
void garnetx_free(void) {}
void garnetx_translate(void) {}
void garnetx_translate_stage3(void) {}
C
"${CC:-clang}" "${shared[@]}" "$work/exports_legacy.c" -o "$lib"
stamp metal2vulkan "$pin" 0
reject 'gm2vrt_abi_version'
printf 'm2vrt-guard-test: 17 checks passed\n'
