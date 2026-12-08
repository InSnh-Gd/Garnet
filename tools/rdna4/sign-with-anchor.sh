#!/bin/bash
# Sign a standalone Mach-O binary, .bundle, or .appex (inner dylibs first, then bundle seal)
# with an AMFIAnchor-compatible certificate chain via rcodesign.
# Usage: bash tools/rdna4/sign-with-anchor.sh [--entitlements <PLIST>] <CA_DIR> <TARGET_PATH>
set -euo pipefail

fail() { printf 'sign-with-anchor.sh: %s\n' "$*" >&2; exit 1; }
entitlements_file=
if [ "${1:-}" = '--entitlements' ]; then
    [ "$#" -ge 4 ] || fail 'Usage: sign-with-anchor.sh [--entitlements <PLIST>] <CA_DIR> <TARGET_PATH>'
    entitlements_file=$2
    shift 2
    [ -f "$entitlements_file" ] && [ ! -L "$entitlements_file" ] || fail "Missing or invalid entitlements plist: $entitlements_file"
fi
[ "$#" -eq 2 ] || fail 'Usage: sign-with-anchor.sh [--entitlements <PLIST>] <CA_DIR> <TARGET_PATH>'

ca_dir=$1
target=$2
RCODESIGN=${RCODESIGN:-rcodesign}

command -v "$RCODESIGN" >/dev/null 2>&1 || fail "Required tool not found: $RCODESIGN (install rcodesign >= 0.29.0)"
for f in leaf.key.pem leaf.cert.pem intermediate.cert.pem root.cert.pem; do
    [ -f "$ca_dir/$f" ] && [ ! -L "$ca_dir/$f" ] || fail "Missing signing material: $ca_dir/$f"
done
[ -e "$target" ] && [ ! -L "$target" ] || fail "Target missing or symlink: $target"

sign_one() {
    local item=$1
    local ent=${2:-}
    local parent base tmp signed
    parent=$(dirname "$item")
    base=$(basename "$item")
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/garnet-sign.XXXXXXXX")
    trap 'rm -rf "$tmp"' RETURN
    signed="$tmp/$base"
    if [ -n "$ent" ]; then
        "$RCODESIGN" sign -C /dev/null --timestamp-url none \
            --pem-file "$ca_dir/leaf.key.pem" \
            --pem-file "$ca_dir/leaf.cert.pem" \
            --pem-file "$ca_dir/intermediate.cert.pem" \
            --pem-file "$ca_dir/root.cert.pem" \
            --entitlements-xml-file "$ent" \
            "$item" "$signed"
    else
        "$RCODESIGN" sign -C /dev/null --timestamp-url none \
            --pem-file "$ca_dir/leaf.key.pem" \
            --pem-file "$ca_dir/leaf.cert.pem" \
            --pem-file "$ca_dir/intermediate.cert.pem" \
            --pem-file "$ca_dir/root.cert.pem" \
            "$item" "$signed"
    fi
    if [ -d "$item" ]; then
        [ -s "$signed/Contents/_CodeSignature/CodeResources" ] || fail "Missing bundle seal: $item"
        if command -v codesign >/dev/null 2>&1; then
            codesign --verify --deep --strict "$signed" >/dev/null || fail "codesign verify failed: $item"
        fi
        local bin dylib sealed_dylib executable_found=0
        for bin in "$signed"/Contents/MacOS/*; do
            [ -f "$bin" ] || continue
            [[ "$bin" == *.dylib ]] && continue
            "$RCODESIGN" verify "$bin" >/dev/null || fail "rcodesign verify failed: $bin"
            executable_found=1
        done
        [ "$executable_found" = 1 ] || fail "Missing signed bundle executable: $item"
        while IFS= read -r -d '' dylib; do
            sealed_dylib="$signed/${dylib#"$item/"}"
            [ -f "$sealed_dylib" ] && [ ! -L "$sealed_dylib" ] || fail "Missing signed dylib: $dylib"
            "$RCODESIGN" verify "$sealed_dylib" >/dev/null || fail "rcodesign verify failed: $dylib"
        done < <(bundle_dylibs "$item")
    else
        "$RCODESIGN" verify "$signed" >/dev/null || fail "rcodesign verify failed: $item"
    fi
    rm -rf "$item"
    mv "$signed" "$parent/$base"
}

bundle_dylibs() {
    local bundle=$1
    if [ -d "$bundle/Contents/MacOS" ]; then
        LC_ALL=C find "$bundle/Contents/MacOS" -maxdepth 1 -type f -name '*.dylib' -print0
    fi
    if [ -d "$bundle/Contents/Resources" ]; then
        LC_ALL=C find "$bundle/Contents/Resources" -maxdepth 2 -type f -name '*.dylib' -print0
    fi
    if [ -d "$bundle/Contents/Frameworks" ]; then
        LC_ALL=C find "$bundle/Contents/Frameworks" -maxdepth 2 -type f -name '*.dylib' -print0
    fi
}

if [ -d "$target" ]; then
    [ ! -L "$target/Contents" ] && [ ! -L "$target/Contents/MacOS" ] \
        && [ ! -L "$target/Contents/Resources" ] && [ ! -L "$target/Contents/Frameworks" ] \
        || fail 'Bundle signing directories must not be symlinks'
    for dylib_dir in "$target/Contents/MacOS" "$target/Contents/Resources" "$target/Contents/Frameworks"; do
        [ -d "$dylib_dir" ] || continue
        bad_links=$(find "$dylib_dir" -maxdepth 2 -type l -name '*.dylib' -print)
        [ -z "$bad_links" ] || fail "Bundle dylib must be a regular file (symlink forbidden): $bad_links"
    done
    while IFS= read -r -d '' dylib; do
        sign_one "$dylib"
    done < <(bundle_dylibs "$target")
    sign_one "$target" "$entitlements_file"
else
    sign_one "$target" "$entitlements_file"
fi
