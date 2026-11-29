#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C
unset CDPATH

die() { printf 'build-host: %s\n' "$*" >&2; exit 1; }

[[ $# -ge 2 ]] || die 'usage: build-host.sh FFX_SDK NEW_OUT_DIR [CXX_FLAGS...]'
pin_dir=$(cd -P -- "$(dirname -- "$0")" && pwd)
source_dir=$(cd -P -- "$1" && pwd) || die 'expected the pinned SDK sdk subdirectory'
out_parent=$(cd -P -- "$(dirname -- "$2")" && pwd) || die 'output parent must exist'
out_dir="$out_parent/$(basename -- "$2")"
shift 2
case "$out_dir/" in
    "$source_dir/"*) die 'output must be outside the SDK source directory' ;;
esac
[[ ! -e "$out_dir" && ! -L "$out_dir" ]] || die 'output directory must not exist'

staged=$(mktemp -d "$out_parent/.fsr3-host.XXXXXXXX")
trap 'rm -rf -- "$staged"' EXIT
while read -r digest relative; do
    input="$source_dir/$relative"
    directory="${input%/*}"
    [[ -f "$input" && ! -L "$input" && $(cd -P -- "$directory" && pwd) == "$directory" ]] ||
        die "missing or symlinked SDK input: $relative"
    mkdir -p -- "$staged/$(dirname -- "$relative")"
    cp -- "$input" "$staged/$relative"
done < "$pin_dir/HOST-SOURCE-SHA256SUMS"
cd -- "$staged"
shasum -a 256 -c "$pin_dir/HOST-SOURCE-SHA256SUMS" >/dev/null || die 'SDK source checksum mismatch'
patch -s -F 0 -p0 < "$pin_dir/host-frame-pair.patch"

for effect in fsr3upscaler frameinterpolation; do
    header=include/FidelityFX/host/ffx_$effect.h
    sed 's/(FFX_SDK_DEFAULT_CONTEXT_SIZE)/(2 * FFX_SDK_DEFAULT_CONTEXT_SIZE)/' "$header" > "$header.tmp"
    mv -- "$header.tmp" "$header"
done

objects=()
for source in src/components/{fsr3upscaler/ffx_fsr3upscaler,frameinterpolation/ffx_frameinterpolation,opticalflow/ffx_opticalflow}.cpp \
              src/shared/{ffx_assert,ffx_breadcrumbs_list,ffx_message,ffx_object_management}.cpp; do
    object="${source##*/}.o"
    "${CXX:-clang++}" -std=c++17 -O2 -Wno-deprecated-declarations "$@" -include "$pin_dir/host-compat.h" \
        -Iinclude -Isrc/shared -include FidelityFX/host/ffx_util.h -c "$source" -o "$object"
    objects+=("$object")
done
"${AR:-ar}" rcs libgarnet-fsr3-host.a "${objects[@]}"
rm -- "${objects[@]}"
cp -- "$pin_dir/LICENSE.txt" LICENSE.txt
mv -- "$staged" "$out_dir"
printf 'Built the pinned FidelityFX host library in %s\n' "$out_dir"
