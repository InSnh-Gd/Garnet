#!/usr/bin/env bash
# Offline verification test suite for tools/rdna4/build-wine-wgl-zink.sh.
# Exercises CLI validation, fail-closed missing inputs, --verify-only on valid
# manifests (both objdump and llvm-readobj backends), tamper/truncation,
# non-PE32+ rejection, symlink rejection, forbidden/unexpected import rejection,
# missing WGL/GL/Zink symbol rejection, and manifest integrity checks.
set -euo pipefail
export LC_ALL=C

REPO=$(cd "$(dirname "$0")/../../.." && pwd -P)
SCRIPT="$REPO/tools/rdna4/build-wine-wgl-zink.sh"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/wine-wgl-zink-test.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

PASS_COUNT=0

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print tolower($1)}'
    else
        shasum -a 256 "$1" | awk '{print tolower($1)}'
    fi
}

pass() {
    PASS_COUNT=$((PASS_COUNT + 1))
}

expect_pass() {
    local label=$1
    shift
    if ! "$@" > "$WORK/out.log" 2>&1; then
        printf 'FAIL (%s): unexpected failure\n' "$label" >&2
        cat "$WORK/out.log" >&2
        exit 1
    fi
    pass
}

expect_fail() {
    local label=$1
    local expected=$2
    shift 2
    if "$@" > "$WORK/out.log" 2>&1; then
        printf 'FAIL (%s): expected failure matching %s, but command succeeded\n' "$label" "$expected" >&2
        cat "$WORK/out.log" >&2
        exit 1
    fi
    if ! grep -F -q -- "$expected" "$WORK/out.log"; then
        printf 'FAIL (%s): expected error containing %s, got:\n' "$label" "$expected" >&2
        cat "$WORK/out.log" >&2
        exit 1
    fi
    pass
}

# Build hermetic mock PE inspectors (both objdump and llvm-readobj formats) so
# this test suite runs cleanly offline without requiring MinGW or LLVM on PATH.
MOCK_BIN="$WORK/mock-bin"
mkdir -p "$MOCK_BIN"

cat > "$MOCK_BIN/mock-objdump" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
mode=$1
file=$2
[ -f "$file" ] || exit 1
magic=$(od -An -tx1 -N2 "$file" 2>/dev/null | tr -d ' \t\r\n' | tr '[:upper:]' '[:lower:]')
[ "$magic" = '4d5a' ] || { echo "mock-objdump: $file: file format not recognized" >&2; exit 1; }
tokens=$(LC_ALL=C tr '\000' '\n' < "$file")
fmt=$(awk -F= '$1=="FORMAT"{print $2; exit}' <<< "$tokens")
arch=$(awk -F= '$1=="ARCH"{print $2; exit}' <<< "$tokens")
pe_magic=$(awk -F= '$1=="PE_MAGIC"{print $2; exit}' <<< "$tokens")
chars=$(awk -F= '$1=="CHARS"{print $2; exit}' <<< "$tokens")
if [ "$mode" = '-f' ]; then
    printf '%s:     file format %s\n' "$file" "${fmt:-pei-x86-64}"
    printf 'architecture: %s, flags 0x00000133:\n' "${arch:-i386:x86-64}"
    exit 0
fi
if [ "$mode" = '-p' ]; then
    printf '%s:     file format %s\n\n' "$file" "${fmt:-pei-x86-64}"
    printf 'Characteristics 0x2022\n'
    printf '\t%s\n' "${chars:-executable large address aware DLL}"
    printf 'Magic\t\t\t%s\n\n' "${pe_magic:-020b	(PE32+)}"
    printf 'The Import Tables:\n'
    awk -F= '$1=="IMPORT"{printf "\tDLL Name: %s\n", $2}' <<< "$tokens"
    printf '\n[Ordinal/Name Pointer] Table -- Ordinal Base 1\n'
    printf '\t          Ordinal   Hint Name\n'
    awk -F= '$1=="EXPORT"{printf "\t[%4d] +base[%4d]  %04x %s\n", n, n+1, n, $2; n++}' <<< "$tokens"
    printf '\n'
    exit 0
fi
exit 1
EOF
chmod +x "$MOCK_BIN/mock-objdump"

cat > "$MOCK_BIN/mock-llvm-readobj" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
mode=$1
file=$2
[ -f "$file" ] || exit 1
magic=$(od -An -tx1 -N2 "$file" 2>/dev/null | tr -d ' \t\r\n' | tr '[:upper:]' '[:lower:]')
[ "$magic" = '4d5a' ] || { echo "mock-llvm-readobj: $file: not a valid COFF file" >&2; exit 1; }
tokens=$(LC_ALL=C tr '\000' '\n' < "$file")
fmt=$(awk -F= '$1=="LLVM_FORMAT"{print $2; exit}' <<< "$tokens")
arch=$(awk -F= '$1=="LLVM_ARCH"{print $2; exit}' <<< "$tokens")
pe_magic=$(awk -F= '$1=="LLVM_MAGIC"{print $2; exit}' <<< "$tokens")
chars=$(awk -F= '$1=="LLVM_CHARS"{print $2; exit}' <<< "$tokens")
case "$mode" in
    --file-headers)
        printf 'Format: %s\n' "${fmt:-COFF-x86-64}"
        printf 'Arch: %s\n' "${arch:-x86_64}"
        printf 'ImageFileHeader {\n  Characteristics [\n    %s\n  ]\n}\n' "${chars:-IMAGE_FILE_DLL (0x2000)}"
        printf 'ImageOptionalHeader {\n  Magic: %s\n}\n' "${pe_magic:-0x20B}"
        ;;
    --coff-imports)
        awk -F= '$1=="IMPORT"{printf "Import {\n  Name: %s\n}\n", $2}' <<< "$tokens"
        ;;
    --coff-exports)
        awk -F= '$1=="EXPORT"{printf "Export {\n  Name: %s\n}\n", $2}' <<< "$tokens"
        ;;
    *)
        exit 1
        ;;
esac
EOF
chmod +x "$MOCK_BIN/mock-llvm-readobj"

# Emit a mock PE32+ DLL containing MZ header + NUL-delimited descriptors/strings.
make_mock_dll() {
    local dest=$1
    shift
    printf 'MZ\x90\x00' > "$dest"
    local tok
    for tok in "$@"; do
        printf '%s\0' "$tok" >> "$dest"
    done
}

write_manifest_for_dir() {
    local dir=$1
    shift
    local f
    : > "$dir/MANIFEST.sha256"
    while IFS= read -r f; do
        [ -n "$f" ] || continue
        printf '%s  %s\n' "$(sha256_file "$dir/$f")" "$f" >> "$dir/MANIFEST.sha256"
    done < <(printf '%s\n' "$@" | LC_ALL=C sort -u)
}

create_valid_stage() {
    local dir=$1
    rm -rf "$dir"
    mkdir -p "$dir"
    make_mock_dll "$dir/opengl32.dll" \
        'FORMAT=pei-x86-64' \
        'ARCH=i386:x86-64' \
        $'PE_MAGIC=020b\t(PE32+)' \
        'CHARS=executable DLL' \
        'LLVM_FORMAT=COFF-x86-64' \
        'LLVM_ARCH=x86_64' \
        'LLVM_MAGIC=0x20B' \
        'LLVM_CHARS=IMAGE_FILE_DLL (0x2000)' \
        'IMPORT=GDI32.dll' \
        'IMPORT=KERNEL32.dll' \
        'IMPORT=msvcrt.dll' \
        'IMPORT=ntdll.dll' \
        'IMPORT=api-ms-win-core-synch-l1-2-0.dll' \
        'IMPORT=libgallium_wgl.dll' \
        'EXPORT=DrvCreateContext' \
        'EXPORT=glBegin' \
        'EXPORT=wglCreateContext' \
        'EXPORT=wglGetProcAddress' \
        'glDispatchCompute'

    make_mock_dll "$dir/libgallium_wgl.dll" \
        'FORMAT=pei-x86-64' \
        'ARCH=i386:x86-64' \
        $'PE_MAGIC=020b\t(PE32+)' \
        'CHARS=executable DLL' \
        'LLVM_FORMAT=COFF-x86-64' \
        'LLVM_ARCH=x86_64' \
        'LLVM_MAGIC=0x20B' \
        'LLVM_CHARS=IMAGE_FILE_DLL (0x2000)' \
        'IMPORT=GDI32.dll' \
        'IMPORT=KERNEL32.dll' \
        'IMPORT=msvcrt.dll' \
        'IMPORT=ntdll.dll' \
        'IMPORT=USER32.dll' \
        'IMPORT=api-ms-win-core-synch-l1-2-0.dll' \
        'EXPORT=DrvCreateContext' \
        'EXPORT=DrvGetProcAddress' \
        'EXPORT=_mesa_glapi_get_proc_address' \
        'vulkan-1.dll' \
        'vkGetInstanceProcAddr' \
        'glDispatchCompute'

    write_manifest_for_dir "$dir" opengl32.dll libgallium_wgl.dll
}

# --- 1. CLI argument validation & fail-closed input checks ---

expect_pass 'help flag' bash "$SCRIPT" --help
expect_fail 'unknown argument' 'unknown argument: --bogus' \
    bash "$SCRIPT" --bogus
expect_fail 'missing mesa-dir and unset GARNET_MESA_SRC' 'Mesa source directory required' \
    env -u GARNET_MESA_SRC bash "$SCRIPT" --out-dir "$WORK/out-missing-mesa"
expect_fail 'missing out-dir' 'output directory required' \
    bash "$SCRIPT" --mesa-dir "$WORK/fake-mesa"
expect_fail 'missing arg for --mesa-dir' '--mesa-dir requires a path argument' \
    bash "$SCRIPT" --mesa-dir
expect_fail 'missing arg for --out-dir' '--out-dir requires a path argument' \
    bash "$SCRIPT" --out-dir
expect_fail 'missing arg for --verify-only' '--verify-only requires a directory argument' \
    bash "$SCRIPT" --verify-only
expect_fail 'invalid --jobs zero' 'invalid --jobs value: 0' \
    bash "$SCRIPT" --jobs 0 --mesa-dir "$WORK/fake-mesa" --out-dir "$WORK/out"
expect_fail 'verify-only combined with mesa-dir' 'cannot be combined with --mesa-dir' \
    bash "$SCRIPT" --verify-only "$WORK/stage" --mesa-dir "$WORK/fake-mesa"
expect_fail 'verify-only combined with out-dir' 'cannot be combined with --out-dir' \
    bash "$SCRIPT" --verify-only "$WORK/stage" --out-dir "$WORK/out"
expect_fail 'retired RDNA4_MESA_SRC rejected' 'RDNA4_MESA_SRC is retired; use GARNET_MESA_SRC' \
    env RDNA4_MESA_SRC=/tmp/old bash "$SCRIPT" --help
expect_fail 'nonexistent mesa-dir rejected' 'Mesa source directory not found' \
    bash "$SCRIPT" --mesa-dir "$WORK/does-not-exist" --out-dir "$WORK/out"

mkdir -p "$WORK/not-mesa"
expect_fail 'mesa-dir missing meson.build rejected' 'missing meson.build' \
    bash "$SCRIPT" --mesa-dir "$WORK/not-mesa" --out-dir "$WORK/out"

mkdir -p "$WORK/fake-mesa"
printf "project('mesa', 'c')\n" > "$WORK/fake-mesa/meson.build"
expect_fail 'out-dir inside mesa-dir rejected' 'out-dir must not be inside mesa-dir' \
    bash "$SCRIPT" --mesa-dir "$WORK/fake-mesa" --out-dir "$WORK/fake-mesa/out"

# --- 2. --verify-only PASS on valid manifests (objdump & llvm-readobj) ---

VALID_STAGE="$WORK/valid-stage"
create_valid_stage "$VALID_STAGE"

expect_pass 'verify-only valid stage with objdump inspector' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$VALID_STAGE"

expect_pass 'verify-only valid stage with llvm-readobj inspector' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-llvm-readobj" \
    bash "$SCRIPT" --verify-only "$VALID_STAGE"

# Static PE import of vulkan-1.dll is also accepted cleanly.
STATIC_VK_STAGE="$WORK/static-vk-stage"
create_valid_stage "$STATIC_VK_STAGE"
make_mock_dll "$STATIC_VK_STAGE/libgallium_wgl.dll" \
    'FORMAT=pei-x86-64' 'ARCH=i386:x86-64' $'PE_MAGIC=020b\t(PE32+)' 'CHARS=executable DLL' \
    'IMPORT=KERNEL32.dll' 'IMPORT=msvcrt.dll' 'IMPORT=vulkan-1.dll' \
    'EXPORT=DrvCreateContext' 'EXPORT=DrvGetProcAddress' 'EXPORT=_mesa_glapi_get_proc_address' \
    'glDispatchCompute'
write_manifest_for_dir "$STATIC_VK_STAGE" opengl32.dll libgallium_wgl.dll
expect_pass 'verify-only accepts direct PE import of vulkan-1.dll' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$STATIC_VK_STAGE"

# --- 3. Tamper, truncation, and non-PE32+ rejection ---

TAMPER_STAGE="$WORK/tamper-stage"
create_valid_stage "$TAMPER_STAGE"
printf 'X' >> "$TAMPER_STAGE/opengl32.dll"
expect_fail 'tampered opengl32.dll rejected' 'SHA-256 mismatch for opengl32.dll' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$TAMPER_STAGE"

TAMPER_WGL="$WORK/tamper-wgl"
create_valid_stage "$TAMPER_WGL"
printf 'X' >> "$TAMPER_WGL/libgallium_wgl.dll"
expect_fail 'tampered libgallium_wgl.dll rejected' 'SHA-256 mismatch for libgallium_wgl.dll' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$TAMPER_WGL"

TRUNC_STAGE="$WORK/trunc-stage"
create_valid_stage "$TRUNC_STAGE"
: > "$TRUNC_STAGE/opengl32.dll"
write_manifest_for_dir "$TRUNC_STAGE" opengl32.dll libgallium_wgl.dll
expect_fail 'zero-byte truncated DLL rejected even with matching manifest' 'is empty (truncated)' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$TRUNC_STAGE"

BAD_MAGIC_STAGE="$WORK/bad-magic-stage"
create_valid_stage "$BAD_MAGIC_STAGE"
printf '\x7fELFnot-a-pe-binary' > "$BAD_MAGIC_STAGE/opengl32.dll"
write_manifest_for_dir "$BAD_MAGIC_STAGE" opengl32.dll libgallium_wgl.dll
expect_fail 'non-PE ELF binary rejected' 'not a PE/MZ binary' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$BAD_MAGIC_STAGE"

PE32_STAGE="$WORK/pe32-32bit-stage"
create_valid_stage "$PE32_STAGE"
make_mock_dll "$PE32_STAGE/opengl32.dll" \
    'FORMAT=pei-i386' 'ARCH=i386' $'PE_MAGIC=010b\t(PE32)' 'CHARS=executable DLL' \
    'IMPORT=KERNEL32.dll' 'IMPORT=libgallium_wgl.dll' \
    'EXPORT=wglCreateContext' 'EXPORT=wglGetProcAddress' 'EXPORT=glBegin'
write_manifest_for_dir "$PE32_STAGE" opengl32.dll libgallium_wgl.dll
expect_fail '32-bit PE32 DLL rejected' 'is not pei-x86-64' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$PE32_STAGE"

NON_DLL_STAGE="$WORK/non-dll-stage"
create_valid_stage "$NON_DLL_STAGE"
make_mock_dll "$NON_DLL_STAGE/opengl32.dll" \
    'FORMAT=pei-x86-64' 'ARCH=i386:x86-64' $'PE_MAGIC=020b\t(PE32+)' 'CHARS=executable' \
    'IMPORT=KERNEL32.dll' 'IMPORT=libgallium_wgl.dll' \
    'EXPORT=wglCreateContext' 'EXPORT=wglGetProcAddress' 'EXPORT=glBegin'
write_manifest_for_dir "$NON_DLL_STAGE" opengl32.dll libgallium_wgl.dll
expect_fail 'PE executable missing DLL characteristic rejected' 'missing PE DLL characteristic' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$NON_DLL_STAGE"

# --- 4. Symlink rejection ---

ln -s "$VALID_STAGE" "$WORK/symlink-dir"
expect_fail 'symlinked verify-only directory rejected' 'output directory must not be a symlink' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$WORK/symlink-dir"

SYM_MANIFEST="$WORK/sym-manifest"
create_valid_stage "$SYM_MANIFEST"
mv "$SYM_MANIFEST/MANIFEST.sha256" "$WORK/external-manifest.sha256"
ln -s "$WORK/external-manifest.sha256" "$SYM_MANIFEST/MANIFEST.sha256"
expect_fail 'symlinked MANIFEST.sha256 rejected' 'MANIFEST.sha256 must not be a symlink' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$SYM_MANIFEST"

SYM_DLL="$WORK/sym-dll"
create_valid_stage "$SYM_DLL"
mv "$SYM_DLL/opengl32.dll" "$WORK/external-opengl32.dll"
ln -s "$WORK/external-opengl32.dll" "$SYM_DLL/opengl32.dll"
expect_fail 'symlinked opengl32.dll rejected' 'manifest entry must not be a symlink' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$SYM_DLL"

SYM_EXTRA="$WORK/sym-extra"
create_valid_stage "$SYM_EXTRA"
ln -s "$VALID_STAGE/opengl32.dll" "$SYM_EXTRA/extra.dll"
expect_fail 'extra symlinked DLL rejected' 'symlinked DLL rejected' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$SYM_EXTRA"

# --- 5. Forbidden LLVM/MinGW runtime & unexpected import rejection ---

for bad_imp in libgcc_s_seh-1.dll libstdc++-6.dll libwinpthread-1.dll libmcfgthread-2.dll LLVM-19.dll; do
    BAD_IMP_DIR="$WORK/bad-imp-${bad_imp}"
    create_valid_stage "$BAD_IMP_DIR"
    make_mock_dll "$BAD_IMP_DIR/libgallium_wgl.dll" \
        'FORMAT=pei-x86-64' 'ARCH=i386:x86-64' $'PE_MAGIC=020b\t(PE32+)' 'CHARS=executable DLL' \
        'IMPORT=KERNEL32.dll' 'IMPORT=msvcrt.dll' "IMPORT=${bad_imp}" \
        'EXPORT=DrvCreateContext' 'EXPORT=DrvGetProcAddress' 'EXPORT=_mesa_glapi_get_proc_address' \
        'vulkan-1.dll' 'vkGetInstanceProcAddr' 'glDispatchCompute'
    write_manifest_for_dir "$BAD_IMP_DIR" opengl32.dll libgallium_wgl.dll
    expect_fail "forbidden runtime import ${bad_imp} rejected" 'imports forbidden LLVM/MinGW runtime DLL' \
        env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
        bash "$SCRIPT" --verify-only "$BAD_IMP_DIR"
done

UNEXP_IMP_DIR="$WORK/unexpected-imp"
create_valid_stage "$UNEXP_IMP_DIR"
make_mock_dll "$UNEXP_IMP_DIR/libgallium_wgl.dll" \
    'FORMAT=pei-x86-64' 'ARCH=i386:x86-64' $'PE_MAGIC=020b\t(PE32+)' 'CHARS=executable DLL' \
    'IMPORT=KERNEL32.dll' 'IMPORT=msvcrt.dll' 'IMPORT=zlib1.dll' \
    'EXPORT=DrvCreateContext' 'EXPORT=DrvGetProcAddress' 'EXPORT=_mesa_glapi_get_proc_address' \
    'vulkan-1.dll' 'vkGetInstanceProcAddr' 'glDispatchCompute'
write_manifest_for_dir "$UNEXP_IMP_DIR" opengl32.dll libgallium_wgl.dll
expect_fail 'unexpected non-system import zlib1.dll rejected' 'imports unexpected non-system DLL: zlib1.dll' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$UNEXP_IMP_DIR"

NO_WGL_IMP="$WORK/no-wgl-imp"
create_valid_stage "$NO_WGL_IMP"
make_mock_dll "$NO_WGL_IMP/opengl32.dll" \
    'FORMAT=pei-x86-64' 'ARCH=i386:x86-64' $'PE_MAGIC=020b\t(PE32+)' 'CHARS=executable DLL' \
    'IMPORT=KERNEL32.dll' 'IMPORT=msvcrt.dll' \
    'EXPORT=wglCreateContext' 'EXPORT=wglGetProcAddress' 'EXPORT=glBegin'
write_manifest_for_dir "$NO_WGL_IMP" opengl32.dll libgallium_wgl.dll
expect_fail 'opengl32.dll missing libgallium_wgl.dll import rejected' 'does not import libgallium_wgl.dll' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$NO_WGL_IMP"

# --- 6. Missing WGL / GL / Zink symbol & Vulkan loader reference rejection ---

NO_WGL_CREATE="$WORK/no-wgl-create"
create_valid_stage "$NO_WGL_CREATE"
make_mock_dll "$NO_WGL_CREATE/opengl32.dll" \
    'FORMAT=pei-x86-64' 'ARCH=i386:x86-64' $'PE_MAGIC=020b\t(PE32+)' 'CHARS=executable DLL' \
    'IMPORT=KERNEL32.dll' 'IMPORT=libgallium_wgl.dll' \
    'EXPORT=wglGetProcAddress' 'EXPORT=glBegin'
write_manifest_for_dir "$NO_WGL_CREATE" opengl32.dll libgallium_wgl.dll
expect_fail 'missing wglCreateContext export rejected' 'missing required export: wglCreateContext' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$NO_WGL_CREATE"

NO_VK_LOADER="$WORK/no-vk-loader"
create_valid_stage "$NO_VK_LOADER"
make_mock_dll "$NO_VK_LOADER/libgallium_wgl.dll" \
    'FORMAT=pei-x86-64' 'ARCH=i386:x86-64' $'PE_MAGIC=020b\t(PE32+)' 'CHARS=executable DLL' \
    'IMPORT=KERNEL32.dll' 'IMPORT=msvcrt.dll' \
    'EXPORT=DrvCreateContext' 'EXPORT=DrvGetProcAddress' 'EXPORT=_mesa_glapi_get_proc_address' \
    'glDispatchCompute'
write_manifest_for_dir "$NO_VK_LOADER" opengl32.dll libgallium_wgl.dll
expect_fail 'missing vulkan-1.dll reference rejected' 'missing vulkan-1.dll Vulkan loader reference' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$NO_VK_LOADER"

NO_COMPUTE="$WORK/no-gl-dispatch-compute"
create_valid_stage "$NO_COMPUTE"
make_mock_dll "$NO_COMPUTE/libgallium_wgl.dll" \
    'FORMAT=pei-x86-64' 'ARCH=i386:x86-64' $'PE_MAGIC=020b\t(PE32+)' 'CHARS=executable DLL' \
    'IMPORT=KERNEL32.dll' 'IMPORT=msvcrt.dll' \
    'EXPORT=DrvCreateContext' 'EXPORT=DrvGetProcAddress' 'EXPORT=_mesa_glapi_get_proc_address' \
    'vulkan-1.dll' 'vkGetInstanceProcAddr'
write_manifest_for_dir "$NO_COMPUTE" opengl32.dll libgallium_wgl.dll
expect_fail 'missing glDispatchCompute rejected' 'glDispatchCompute missing' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$NO_COMPUTE"

# --- 7. Manifest integrity edge cases ---

NO_MANIFEST="$WORK/no-manifest"
create_valid_stage "$NO_MANIFEST"
rm -f "$NO_MANIFEST/MANIFEST.sha256"
expect_fail 'missing MANIFEST.sha256 rejected' 'missing MANIFEST.sha256' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$NO_MANIFEST"

TRAVERSAL_MANIFEST="$WORK/traversal-manifest"
create_valid_stage "$TRAVERSAL_MANIFEST"
printf '%s  ../opengl32.dll\n' "$(sha256_file "$TRAVERSAL_MANIFEST/opengl32.dll")" > "$TRAVERSAL_MANIFEST/MANIFEST.sha256"
expect_fail 'path traversal in MANIFEST.sha256 rejected' 'malformed entry' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$TRAVERSAL_MANIFEST"

DUP_MANIFEST="$WORK/dup-manifest"
create_valid_stage "$DUP_MANIFEST"
cp "$DUP_MANIFEST/MANIFEST.sha256" "$WORK/dup.tmp"
cat "$WORK/dup.tmp" >> "$DUP_MANIFEST/MANIFEST.sha256"
expect_fail 'duplicate entry in MANIFEST.sha256 rejected' 'duplicate entry' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$DUP_MANIFEST"

EXTRA_DLL="$WORK/extra-dll"
create_valid_stage "$EXTRA_DLL"
cp "$EXTRA_DLL/opengl32.dll" "$EXTRA_DLL/rogue.dll"
expect_fail 'unlisted extra DLL in stage dir rejected' 'unlisted DLL not covered by MANIFEST.sha256: rogue.dll' \
    env GARNET_PE_INSPECTOR="$MOCK_BIN/mock-objdump" \
    bash "$SCRIPT" --verify-only "$EXTRA_DLL"

printf 'wine-wgl-zink-test: %d cases passed\n' "$PASS_COUNT"
