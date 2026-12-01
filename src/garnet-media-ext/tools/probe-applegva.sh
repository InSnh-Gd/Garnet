#!/usr/bin/env bash
# Read-only macOS probe for AppleGVA, vendor VADriver bundles, VT XPC sandboxes,
# GarnetAccelerator IORegistry properties, and MediaExtension registration.
# Performs zero system mutations and requires no elevated privileges.
set -euo pipefail

if [ "$(uname -s)" != "Darwin" ]; then
    printf 'probe-applegva.sh: must be run on macOS (detected %s)\n' "$(uname -s)" >&2
    exit 2
fi

section() {
    printf '\n=== %s ===\n' "$1"
}

dump_plist_keys() {
    local plist=$1
    [ -f "$plist" ] || { printf '  (missing: %s)\n' "$plist"; return 0; }
    printf -- '--- %s ---\n' "$plist"
    plutil -p "$plist" 2>/dev/null \
        | grep -E 'CFBundleIdentifier|CFBundleExecutable|CFBundleVersion|IOGVA|IOVA|MetalPlugin|IOCFPlugIn|AccelCaps|EXExtension|Codec' \
        || printf '  (no matching keys)\n'
}

dump_exports() {
    local bin=$1
    if [ ! -f "$bin" ]; then
        printf '  (not on disk / dyld shared cache only: %s)\n' "$bin"
        return 0
    fi
    printf -- '--- %s ---\n' "$bin"
    otool -L "$bin" 2>/dev/null || true
    if command -v dyld_info >/dev/null 2>&1; then
        dyld_info -exports "$bin" 2>/dev/null | head -n 120 || true
    else
        nm -gU "$bin" 2>/dev/null | head -n 120 || true
    fi
}

section "1. Host Version & Architecture"
sw_vers
uname -m
sysctl -n kern.osversion 2>/dev/null || true

section "2. AppleGVA & Vendor VA Bundles"
ls -ld \
    /System/Library/PrivateFrameworks/AppleGVA.framework \
    /System/Library/Extensions/AMDRadeonVADriver*.bundle \
    /System/Library/Extensions/AppleIntel*VADriver*.bundle \
    /System/Library/Video/Plug-Ins/AppleGVA*.bundle \
    /System/Library/Video/Plug-Ins/AV1*.bundle \
    /Library/GPUBundles/Garnet*.bundle \
    2>&1 || true

section "3. AppleGVA & AMD Bundle Plist Keys"
dump_plist_keys /System/Library/PrivateFrameworks/AppleGVA.framework/Versions/A/Resources/Info.plist
for bundle in \
    /System/Library/Extensions/AMDRadeonVADriver.bundle \
    /System/Library/Extensions/AMDRadeonVADriver2.bundle \
    /System/Library/Extensions/AMDRadeonX6000.kext \
    /System/Library/Video/Plug-Ins/AppleGVAHEVCDecoder.bundle \
    /System/Library/Video/Plug-Ins/AppleGVAHEVCEncoder.bundle \
    /System/Library/Video/Plug-Ins/AppleGVAVPXDecoder.bundle; do
    dump_plist_keys "$bundle/Contents/Info.plist"
done

section "4. On-Disk Symbol Exports (VADriver & Video Plug-Ins)"
for bin in \
    /System/Library/PrivateFrameworks/AppleGVA.framework/Versions/A/AppleGVA \
    /System/Library/Extensions/AMDRadeonVADriver.bundle/Contents/MacOS/AMDRadeonVADriver \
    /System/Library/Extensions/AMDRadeonVADriver2.bundle/Contents/MacOS/AMDRadeonVADriver2 \
    /System/Library/Video/Plug-Ins/AppleGVAHEVCDecoder.bundle/Contents/MacOS/AppleGVAHEVCDecoder \
    /System/Library/Video/Plug-Ins/AppleGVAHEVCEncoder.bundle/Contents/MacOS/AppleGVAHEVCEncoder \
    /System/Library/Video/Plug-Ins/AppleGVAVPXDecoder.bundle/Contents/MacOS/AppleGVAVPXDecoder; do
    dump_exports "$bin"
done

section "5. VT XPC Sandbox Profile Rules"
for sb in \
    /System/Library/Frameworks/VideoToolbox.framework/Versions/A/XPCServices/VTDecoderXPCService.xpc/Contents/Resources/VTDecoderSandboxProfile.sb \
    /System/Library/Frameworks/VideoToolbox.framework/Versions/A/XPCServices/VTEncoderXPCService.xpc/Contents/Resources/VTEncoderSandboxProfile.sb \
    /System/Library/Sandbox/Profiles/media-extension-video-decoder.sb; do
    if [ -f "$sb" ]; then
        printf -- '--- %s ---\n' "$sb"
        grep -nE 'file-map-executable|file-read|system-graphics|GPUBundles|Extensions|Plug-Ins|iokit-open' "$sb" || true
    else
        printf '  (missing: %s)\n' "$sb"
    fi
done

section "6. Live GarnetAccelerator IORegistry Properties"
ioreg -rc GarnetAccelerator -d 1 2>/dev/null \
    | grep -E 'GarnetAccelerator|MetalPlugin|IOGVA|IOVA|IOAccel|AccelCaps|Garnet,' \
    || printf '  (GarnetAccelerator not present)\n'

section "7. MediaExtension Registration Status"
pluginkit -m -p com.apple.mediaextension.videodecoder -v 2>&1 || true
