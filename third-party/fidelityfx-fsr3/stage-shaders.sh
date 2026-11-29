#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C
unset CDPATH

[[ $# == 3 ]] || { printf '%s\n' 'usage: stage-shaders.sh HLSL_SHADERS NEW_RESOURCE_DIR OUTPUT_HEADER' >&2; exit 1; }
pin=$(cd -P -- "$(dirname -- "$0")" && pwd)
source=$(cd -P -- "$1" && pwd)
destination=$2
header=$3
mkdir -- "$destination"
trap 'rm -rf -- "$destination"; rm -f -- "$header.tmp"' EXIT
sed -n '1p' "$source/BUILD-TOOLS.txt" | awk '
    NR == 1 && /^libdxcompiler\.(so|dylib): [[:alnum:] ().-]+$/ { print "#define GARNET_FSR3_DXC \"" $0 "\""; ok = 1 }
    END { if (!ok) exit 1 }
' > "$header.tmp"
awk '/^Commit: [0-9a-f]+$/ { print "#define GARNET_FSR3_SDK \"" $2 "\""; ok = 1 }
     END { if (!ok) exit 1 }' "$pin/NOTICE" >> "$header.tmp"
cp -- "$source/SHA256SUMS" "$destination/SHA256SUMS"
printf '%s\n' 'static const GarnetFSR3Module garnet_fsr3_modules[] = {' >> "$header.tmp"
while IFS=' ' read -r digest relative; do
    [[ $digest =~ ^[0-9a-f]{64}$ ]]
    [[ $relative == garnet/frame-ui.spv || $relative =~ ^(fsr3upscaler|opticalflow|frameinterpolation)/ffx_[a-z0-9_]+\.half[01]\.[01]+\.spv$ ]]
    [[ -f $source/$relative && ! -L $source/$relative && ! -L $source/${relative%/*} && ! -e $destination/$relative ]]
    mkdir -p -- "$destination/${relative%/*}"
    cp -- "$source/$relative" "$destination/$relative"
    printf '    {"%s", "%s"},\n' "$relative" "$digest" >> "$header.tmp"
done < "$destination/SHA256SUMS"
[[ $(wc -l < "$destination/SHA256SUMS") -eq 1485 && -f $destination/garnet/frame-ui.spv ]]
(cd -- "$destination" && shasum -a 256 --status -c SHA256SUMS)
cp -- "$pin/NOTICE" "$pin/LICENSE.txt" "$source/BUILD-TOOLS.txt" "$destination/"
printf '%s\n' '};' >> "$header.tmp"
mv -- "$header.tmp" "$header"
trap - EXIT
