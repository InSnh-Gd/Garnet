#!/usr/bin/env bash
# Reproducible MinGW-w64 x86_64 cross-build and PE32+ verification script for
# Windows Mesa WGL Zink (opengl32.dll + libgallium_wgl.dll) used inside
# Wine / CrossOver bottles on top of Garnet's Vulkan bridge.
#
# Usage:
#   build-wine-wgl-zink.sh --mesa-dir <path> --out-dir <path> [options]
#   GARNET_MESA_SRC=<path> build-wine-wgl-zink.sh --out-dir <path> [options]
#   build-wine-wgl-zink.sh --verify-only <out-dir>
#
# Options:
#   --mesa-dir <path>       Mesa source checkout (or set GARNET_MESA_SRC; read-only)
#   --out-dir <path>        Staging directory for DLLs and MANIFEST.sha256
#   --build-dir <path>      Optional Meson build directory (default: temporary, auto-cleaned)
#   --cross-prefix <triple> MinGW-w64 toolchain prefix (default: GARNET_MINGW_PREFIX or x86_64-w64-mingw32)
#   --jobs <N>              Parallel ninja jobs (default: host CPU count)
#   --no-strip              Keep unstripped DLL symbols
#   --verify-only <dir>     Audit an already-staged output directory and MANIFEST.sha256
#   -h, --help              Show this help text
#
# Environment:
#   GARNET_MESA_SRC         Fallback Mesa checkout path when --mesa-dir is omitted
#   GARNET_MINGW_PREFIX     Fallback MinGW cross-prefix (default: x86_64-w64-mingw32)
#   GARNET_PE_INSPECTOR     Optional explicit path to objdump or llvm-readobj for PE32+ auditing
set -euo pipefail
export LC_ALL=C

SCRIPT_NAME=${0##*/}
REPO_ROOT=$(cd "$(dirname "$0")/../.." && pwd -P)

fail() {
    printf '%s: ERROR: %s\n' "$SCRIPT_NAME" "$*" >&2
    exit 1
}

reject_retired_env() {
    local suffix name
    for suffix in MESA_SRC M2V_SRC M2V_DIR RADV_LIB XLATE_LIB ALLOW_STALE_XLATE; do
        name="RDNA4_${suffix}"
        if declare -p "$name" >/dev/null 2>&1; then
            [ "$suffix" != M2V_DIR ] || suffix=M2V_SRC
            fail "$name is retired; use GARNET_$suffix"
        fi
    done
}

usage() {
    cat >&2 <<'EOF'
Usage:
  build-wine-wgl-zink.sh --mesa-dir <path> --out-dir <path> [options]
  GARNET_MESA_SRC=<path> build-wine-wgl-zink.sh --out-dir <path> [options]
  build-wine-wgl-zink.sh --verify-only <out-dir>

Options:
  --mesa-dir <path>       Mesa source checkout (or GARNET_MESA_SRC; treated read-only)
  --out-dir <path>        Destination directory for opengl32.dll, libgallium_wgl.dll, MANIFEST.sha256
  --build-dir <path>      Optional Meson build directory (default: temporary, removed on exit)
  --cross-prefix <triple> MinGW-w64 cross-compiler prefix (default: x86_64-w64-mingw32)
  --jobs <N>              Parallel ninja build jobs
  --no-strip              Skip stripping unneeded symbols from staged DLLs
  --verify-only <dir>     Verify staged DLLs, MANIFEST.sha256, PE32+ headers, imports, and exports
  -h, --help              Show this help message
EOF
}

default_jobs() {
    if command -v nproc >/dev/null 2>&1; then
        nproc
    elif command -v sysctl >/dev/null 2>&1; then
        sysctl -n hw.ncpu 2>/dev/null || printf '4\n'
    else
        printf '4\n'
    fi
}

sha256_file() {
    local file=$1
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$file" | awk '{print tolower($1)}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$file" | awk '{print tolower($1)}'
    else
        fail 'neither sha256sum nor shasum is available'
    fi
}

# Resolve a possibly non-existent target path cleanly without dereferencing a symlink leaf.
resolve_path_no_symlink() {
    local raw=$1
    local cur suffix=''
    [ -n "$raw" ] || fail 'empty path argument'
    case "$raw" in
        /*) cur=$raw ;;
        *) cur="$PWD/$raw" ;;
    esac
    # Strip trailing slashes (except root /)
    while [ "$cur" != '/' ] && [ "${cur%/}" != "$cur" ]; do
        cur=${cur%/}
    done
    # Reject explicit symlink at target itself
    [ ! -L "$cur" ] || fail "symlink rejected: $raw"
    while [ ! -d "$cur" ]; do
        [ ! -L "$cur" ] || fail "symlink component rejected: $cur"
        [ ! -e "$cur" ] || fail "path exists and is not a directory: $cur"
        suffix="/$(basename "$cur")$suffix"
        cur=$(dirname "$cur")
    done
    [ ! -L "$cur" ] || fail "symlink directory rejected: $cur"
    cur=$(cd "$cur" && pwd -P)
    case "$suffix/" in
        */../*|*/./*) fail "unresolved relative component in path: $raw" ;;
    esac
    printf '%s\n' "${cur%/}${suffix}"
}

detect_pe_inspector() {
    local cross_prefix=$1
    local candidate kind

    if [ -n "${GARNET_PE_INSPECTOR:-}" ]; then
        candidate=$GARNET_PE_INSPECTOR
        [ -x "$candidate" ] || candidate=$(command -v "$candidate" 2>/dev/null || true)
        [ -n "$candidate" ] || fail "GARNET_PE_INSPECTOR not executable: $GARNET_PE_INSPECTOR"
        case "${candidate##*/}" in
            *readobj*) kind=llvm-readobj ;;
            *objdump*) kind=objdump ;;
            *)
                if "$candidate" --help 2>&1 | grep -q -- '--coff-imports'; then
                    kind=llvm-readobj
                else
                    kind=objdump
                fi
                ;;
        esac
        PE_INSPECTOR=$candidate
        PE_INSPECTOR_KIND=$kind
        return 0
    fi

    if command -v "${cross_prefix}-objdump" >/dev/null 2>&1; then
        PE_INSPECTOR=$(command -v "${cross_prefix}-objdump")
        PE_INSPECTOR_KIND=objdump
        return 0
    fi

    if command -v llvm-readobj >/dev/null 2>&1; then
        PE_INSPECTOR=$(command -v llvm-readobj)
        PE_INSPECTOR_KIND=llvm-readobj
        return 0
    fi

    if command -v objdump >/dev/null 2>&1; then
        if objdump --info 2>&1 | grep -q 'pei-x86-64'; then
            PE_INSPECTOR=$(command -v objdump)
            PE_INSPECTOR_KIND=objdump
            return 0
        fi
    fi

    fail "no PE32+ inspector found (install ${cross_prefix}-objdump, llvm-readobj, or PE-capable objdump)"
}

has_nul_string() {
    local file=$1
    local needle=$2
    local count
    count=$(LC_ALL=C tr '\000' '\n' < "$file" | LC_ALL=C grep -F -x -c -- "$needle" || true)
    [ "${count:-0}" -gt 0 ]
}

check_mz_magic() {
    local file=$1
    local magic
    magic=$(od -An -tx1 -N2 "$file" 2>/dev/null | tr -d ' \t\r\n' | tr '[:upper:]' '[:lower:]')
    [ "$magic" = '4d5a' ] || fail "not a PE/MZ binary (magic=${magic:-empty}): $file"
}

pe_inspect_header_and_validate() {
    local file=$1
    check_mz_magic "$file"
    if [ "$PE_INSPECTOR_KIND" = 'llvm-readobj' ]; then
        local hdr
        hdr=$("$PE_INSPECTOR" --file-headers "$file" 2>&1) \
            || fail "PE header inspection failed for $file"
        grep -q 'Format: COFF-x86-64' <<< "$hdr" \
            || fail "$file is not COFF-x86-64 PE32+"
        grep -q 'Arch: x86_64' <<< "$hdr" \
            || fail "$file architecture is not x86_64"
        grep -Eq 'Magic:[[:space:]]+0x0*20[bB]([^0-9a-fA-F]|$)' <<< "$hdr" \
            || fail "$file optional header Magic is not PE32+ (0x20B)"
        grep -q 'IMAGE_FILE_DLL' <<< "$hdr" \
            || fail "$file is missing IMAGE_FILE_DLL characteristic"
    else
        local fhdr phdr
        fhdr=$("$PE_INSPECTOR" -f "$file" 2>&1) \
            || fail "PE file-header inspection failed for $file"
        phdr=$("$PE_INSPECTOR" -p "$file" 2>&1) \
            || fail "PE private-header inspection failed for $file"
        grep -q 'file format pei-x86-64' <<< "$fhdr" \
            || fail "$file is not pei-x86-64 (PE32+)"
        grep -q 'architecture: i386:x86-64' <<< "$fhdr" \
            || fail "$file architecture is not i386:x86-64"
        grep -Eq 'Magic[[:space:]]+020[bB][[:space:]]+\(PE32\+\)' <<< "$phdr" \
            || fail "$file optional header Magic is not 020b (PE32+)"
        grep -Eq 'Characteristics 0x|DLL' <<< "$phdr" \
            || fail "$file missing PE characteristics header"
        if grep -q 'Characteristics 0x' <<< "$phdr"; then
            awk '
                /^Characteristics 0x/ { in_c = 1; next }
                in_c && /^[[:space:]]/ { if ($0 ~ /(^|[[:space:]])DLL([[:space:]]|$)/) found = 1; next }
                in_c { in_c = 0 }
                END { exit !found }
            ' <<< "$phdr" || fail "$file is missing PE DLL characteristic"
        fi
    fi
}

pe_list_imports() {
    local file=$1
    if [ "$PE_INSPECTOR_KIND" = 'llvm-readobj' ]; then
        "$PE_INSPECTOR" --coff-imports "$file" 2>/dev/null | awk '
            /^Import \{/ { in_imp = 1; next }
            in_imp && /^[[:space:]]*Name:/ {
                sub(/^[[:space:]]*Name:[[:space:]]*/, "", $0)
                print tolower($0)
                in_imp = 0
            }
        ' | sort -u
    else
        "$PE_INSPECTOR" -p "$file" 2>/dev/null | awk '
            /^[[:space:]]*DLL Name:/ {
                sub(/^[[:space:]]*DLL Name:[[:space:]]*/, "", $0)
                print tolower($0)
            }
        ' | sort -u
    fi
}

pe_list_exports() {
    local file=$1
    if [ "$PE_INSPECTOR_KIND" = 'llvm-readobj' ]; then
        "$PE_INSPECTOR" --coff-exports "$file" 2>/dev/null | awk '
            /^Export \{/ { in_exp = 1; next }
            in_exp && /^[[:space:]]*Name:/ {
                sub(/^[[:space:]]*Name:[[:space:]]*/, "", $0)
                print $0
                in_exp = 0
            }
        ' | sort -u
    else
        "$PE_INSPECTOR" -p "$file" 2>/dev/null | awk '
            /^\[Ordinal\/Name Pointer\] Table/ { in_exp = 1; next }
            in_exp && /^[[:space:]]*$/ { in_exp = 0; next }
            in_exp && /^[[:space:]]*\[[[:space:]]*[0-9]+\]/ { print $NF }
        ' | sort -u
    fi
}

is_allowed_windows_import() {
    local dll_lower=$1
    local self_name=$2

    # Explicitly reject LLVM and MinGW runtime DLLs first with a clear diagnostic.
    case "$dll_lower" in
        *llvm*|libgcc*|libstdc++*|libwinpthread*|libmcfgthread*|libgomp*|libquadmath*|libatomic*)
            return 2
            ;;
    esac

    # opengl32.dll links against sibling libgallium_wgl.dll.
    if [ "$self_name" = 'opengl32.dll' ] && [ "$dll_lower" = 'libgallium_wgl.dll' ]; then
        return 0
    fi

    # Strict allowlist: Windows system DLLs + Wine/Windows Vulkan loader only.
    case "$dll_lower" in
        kernel32.dll|gdi32.dll|user32.dll|msvcrt.dll|ucrtbase.dll|ntdll.dll|\
        advapi32.dll|ws2_32.dll|version.dll|shell32.dll|ole32.dll|bcrypt.dll|\
        synchronization.dll|vulkan-1.dll|api-ms-win-*.dll)
            return 0
            ;;
    esac

    return 1
}

audit_pe_dll() {
    local file=$1
    local name=${file##*/}
    local imports exports imp rc sym

    [ ! -L "$file" ] || fail "staged DLL must not be a symlink: $file"
    [ -f "$file" ] || fail "staged DLL missing or not a regular file: $file"
    [ -s "$file" ] || fail "staged DLL is empty (truncated): $file"

    pe_inspect_header_and_validate "$file"

    imports=$(pe_list_imports "$file")
    [ -n "$imports" ] || fail "$name has empty PE import table (corrupt or truncated)"

    while IFS= read -r imp; do
        [ -n "$imp" ] || continue
        rc=0
        is_allowed_windows_import "$imp" "$name" || rc=$?
        if [ "$rc" -eq 2 ]; then
            fail "$name imports forbidden LLVM/MinGW runtime DLL: $imp"
        elif [ "$rc" -ne 0 ]; then
            fail "$name imports unexpected non-system DLL: $imp"
        fi
    done <<< "$imports"

    exports=$(pe_list_exports "$file")
    [ -n "$exports" ] || fail "$name has empty PE export table"

    case "$name" in
        opengl32.dll)
            grep -F -x -q 'libgallium_wgl.dll' <<< "$imports" \
                || fail "opengl32.dll does not import libgallium_wgl.dll"
            for sym in wglCreateContext wglGetProcAddress glBegin; do
                grep -F -x -q "$sym" <<< "$exports" \
                    || fail "opengl32.dll missing required export: $sym"
            done
            ;;
        libgallium_wgl.dll)
            for sym in DrvCreateContext DrvGetProcAddress _mesa_glapi_get_proc_address; do
                grep -F -x -q "$sym" <<< "$exports" \
                    || fail "libgallium_wgl.dll missing required export: $sym"
            done
            # Zink loads vulkan-1.dll either via static PE import or util_dl_open("vulkan-1.dll").
            if ! grep -F -x -q 'vulkan-1.dll' <<< "$imports"; then
                if ! has_nul_string "$file" 'vulkan-1.dll' || ! has_nul_string "$file" 'vkGetInstanceProcAddr'; then
                    fail "libgallium_wgl.dll missing vulkan-1.dll Vulkan loader reference"
                fi
            fi
            ;;
    esac
}

verify_staged_dir() {
    local dir=$1
    local cross_prefix=$2
    local manifest="$dir/MANIFEST.sha256"
    local line expected_hash fname actual_hash seen=' ' count=0
    local entry base

    [ -n "$dir" ] || fail 'verify directory is required'
    [ ! -L "$dir" ] || fail "output directory must not be a symlink: $dir"
    [ -d "$dir" ] || fail "output directory does not exist: $dir"

    [ ! -L "$manifest" ] || fail "MANIFEST.sha256 must not be a symlink: $manifest"
    [ -f "$manifest" ] || fail "missing MANIFEST.sha256 in $dir"
    [ -s "$manifest" ] || fail "MANIFEST.sha256 is empty in $dir"

    detect_pe_inspector "$cross_prefix"

    while IFS= read -r line || [ -n "$line" ]; do
        [ -n "$line" ] || fail "blank line in $manifest"
        [[ "$line" =~ ^([0-9a-f]{64})[[:space:]][[:space:]]([^/[:space:]]+)$ ]] \
            || fail "malformed entry in $manifest: $line"
        expected_hash=${BASH_REMATCH[1]}
        fname=${BASH_REMATCH[2]}
        case "$fname" in
            .|..|*/*) fail "unsafe filename in $manifest: $fname" ;;
            *.dll) ;;
            *) fail "unexpected non-DLL entry in $manifest: $fname" ;;
        esac
        case "$seen" in
            *" $fname "*) fail "duplicate entry in $manifest: $fname" ;;
        esac
        seen="$seen$fname "
        count=$((count + 1))

        local target="$dir/$fname"
        [ ! -L "$target" ] || fail "manifest entry must not be a symlink: $target"
        [ -f "$target" ] || fail "manifest entry missing: $target"
        actual_hash=$(sha256_file "$target")
        [ "$actual_hash" = "$expected_hash" ] \
            || fail "SHA-256 mismatch for $fname (expected $expected_hash, got $actual_hash)"
    done < "$manifest"

    [ "$count" -ge 2 ] || fail "MANIFEST.sha256 must list at least opengl32.dll and libgallium_wgl.dll"

    # Reject any unlisted or symlinked DLLs present in the staged directory.
    shopt -s nullglob
    for entry in "$dir"/*.dll "$dir"/*.DLL; do
        [ ! -L "$entry" ] || fail "symlinked DLL rejected: $entry"
        base=${entry##*/}
        case "$seen" in
            *" $base "*) ;;
            *) fail "unlisted DLL not covered by MANIFEST.sha256: $base" ;;
        esac
    done
    shopt -u nullglob

    # Required pair must both be present in the manifest.
    for base in opengl32.dll libgallium_wgl.dll; do
        case "$seen" in
            *" $base "*) ;;
            *) fail "required DLL missing from MANIFEST.sha256: $base" ;;
        esac
    done

    # Audit every staged DLL listed in MANIFEST.sha256.
    for base in $seen; do
        audit_pe_dll "$dir/$base"
    done

    # Verify OpenGL 4.6 entrypoint availability (glDispatchCompute exported by opengl32.dll
    # or present in Mesa WGL's glapi dispatch table resolved via wglGetProcAddress).
    local gl_exports
    gl_exports=$(pe_list_exports "$dir/opengl32.dll")
    if ! grep -F -x -q 'glDispatchCompute' <<< "$gl_exports"; then
        if ! has_nul_string "$dir/libgallium_wgl.dll" 'glDispatchCompute'; then
            fail 'glDispatchCompute missing from opengl32.dll exports and libgallium_wgl.dll dispatch table'
        fi
    fi

    printf '%s: verified %d PE32+ x86_64 DLL(s) in %s\n' "$SCRIPT_NAME" "$count" "$dir" >&2
}

detect_thread_model() {
    local cc=$1
    local vout
    vout=$("$cc" -v 2>&1 || true)
    if grep -Eq 'Thread model:[[:space:]]*mcf|--enable-threads=mcf' <<< "$vout"; then
        printf 'mcf\n'
    elif grep -Eq 'Thread model:[[:space:]]*posix|--enable-threads=posix' <<< "$vout"; then
        printf 'posix\n'
    else
        printf 'win32\n'
    fi
}

compiler_supports_flag() {
    local cc=$1
    local flag=$2
    local tmpdir tmp
    tmpdir=$(mktemp -d "${TMPDIR:-/tmp}/wgl-zink-flag.XXXXXX")
    tmp="$tmpdir/probe.c"
    printf 'int garnet_probe(void) { return 0; }\n' > "$tmp"
    local rc=0
    "$cc" "$flag" -c "$tmp" -o "$tmpdir/probe.o" >/dev/null 2>&1 || rc=$?
    rm -rf "$tmpdir"
    return "$rc"
}

linker_supports_flag() {
    local cc=$1
    local flag=$2
    local tmpdir tmp
    tmpdir=$(mktemp -d "${TMPDIR:-/tmp}/wgl-zink-ldflag.XXXXXX")
    tmp="$tmpdir/probe.c"
    printf 'int garnet_probe(void) { return 0; }\n' > "$tmp"
    local rc=0
    "$cc" -shared "$flag" "$tmp" -o "$tmpdir/probe.dll" >/dev/null 2>&1 || rc=$?
    rm -rf "$tmpdir"
    return "$rc"
}

meson_array() {
    local out='' item esc
    for item in "$@"; do
        esc=${item//\'/\\\'}
        if [ -n "$out" ]; then
            out+=", "
        fi
        out+="'$esc'"
    done
    printf '[%s]' "$out"
}

generate_cross_file() {
    local cross_file=$1
    local cross_prefix=$2
    local mesa_dir=$3
    local build_dir=$4

    local cc="${cross_prefix}-gcc"
    local cxx="${cross_prefix}-g++"
    local ar="${cross_prefix}-ar"
    local strip_bin="${cross_prefix}-strip"
    local windres="${cross_prefix}-windres"

    local thread_model
    thread_model=$(detect_thread_model "$cc")

    local -a c_args=()
    local -a link_args=(-static-libgcc -static-libstdc++)

    local rel_mesa=''
    if command -v realpath >/dev/null 2>&1; then
        rel_mesa=$(realpath -m --relative-to="$build_dir" "$mesa_dir" 2>/dev/null || true)
    fi

    if compiler_supports_flag "$cc" "-ffile-prefix-map=${mesa_dir}=/mesa-src"; then
        c_args+=("-ffile-prefix-map=${mesa_dir}=/mesa-src" "-ffile-prefix-map=${build_dir}=/mesa-build")
        if [ -n "$rel_mesa" ] && [ "$rel_mesa" != "$mesa_dir" ]; then
            c_args+=("-ffile-prefix-map=${rel_mesa}=/mesa-src")
        fi
    fi

    if linker_supports_flag "$cc" '-Wl,--no-insert-timestamp'; then
        link_args+=('-Wl,--no-insert-timestamp')
    fi

    case "$thread_model" in
        mcf)
            link_args+=('-Wl,-Bstatic,--whole-archive' '-lmcfgthread' '-Wl,--no-whole-archive,-Bdynamic')
            ;;
        posix)
            link_args+=('-Wl,-Bstatic,--whole-archive' '-lwinpthread' '-Wl,--no-whole-archive,-Bdynamic')
            ;;
    esac

    local c_args_str link_args_str
    c_args_str=$(meson_array "${c_args[@]+"${c_args[@]}"}")
    link_args_str=$(meson_array "${link_args[@]}")

    cat > "$cross_file" <<EOF
[binaries]
c = '$(command -v "$cc")'
cpp = '$(command -v "$cxx")'
ar = '$(command -v "$ar")'
strip = '$(command -v "$strip_bin")'
windres = '$(command -v "$windres")'
pkg-config = 'false'

[built-in options]
c_args = $c_args_str
cpp_args = $c_args_str
c_link_args = $link_args_str
cpp_link_args = $link_args_str

[host_machine]
system = 'windows'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
EOF
}

write_manifest() {
    local dir=$1
    shift
    local manifest_tmp="$dir/.MANIFEST.sha256.tmp.$$"
    local manifest="$dir/MANIFEST.sha256"
    local name hash
    : > "$manifest_tmp"
    while IFS= read -r name; do
        [ -n "$name" ] || continue
        hash=$(sha256_file "$dir/$name")
        printf '%s  %s\n' "$hash" "$name" >> "$manifest_tmp"
    done < <(printf '%s\n' "$@" | LC_ALL=C sort -u)
    mv -f "$manifest_tmp" "$manifest"
}

build_and_stage() {
    local mesa_dir=$1
    local out_dir=$2
    local build_dir=$3
    local cross_prefix=$4
    local jobs=$5
    local do_strip=$6

    [ -d "$mesa_dir" ] || fail "Mesa source directory not found: $mesa_dir"
    [ -f "$mesa_dir/meson.build" ] || fail "not a Mesa checkout (missing meson.build): $mesa_dir"
    mesa_dir=$(cd "$mesa_dir" && pwd -P)

    out_dir=$(resolve_path_no_symlink "$out_dir")
    case "$out_dir/" in
        "$mesa_dir/"*) fail "out-dir must not be inside mesa-dir ($mesa_dir)" ;;
    esac

    local tool
    for tool in meson ninja python3 bison flex "${cross_prefix}-gcc" "${cross_prefix}-g++" "${cross_prefix}-ar" "${cross_prefix}-strip" "${cross_prefix}-windres"; do
        command -v "$tool" >/dev/null 2>&1 || fail "missing required build tool: $tool"
    done
    detect_pe_inspector "$cross_prefix"

    local auto_clean_build=0
    if [ -z "$build_dir" ]; then
        build_dir=$(mktemp -d "${TMPDIR:-/tmp}/garnet-wine-wgl-zink.XXXXXX")
        auto_clean_build=1
        trap 'rm -rf "$build_dir"' EXIT
    else
        build_dir=$(resolve_path_no_symlink "$build_dir")
        case "$build_dir/" in
            "$mesa_dir/"*) fail "build-dir must not be inside mesa-dir ($mesa_dir)" ;;
            "$out_dir/"*) fail "build-dir must not be inside out-dir ($out_dir)" ;;
        esac
        rm -rf "$build_dir"
        mkdir -p "$build_dir"
    fi

    local cross_file="$build_dir/mingw-w64-x86_64.cross"
    local meson_dir="$build_dir/meson"
    generate_cross_file "$cross_file" "$cross_prefix" "$mesa_dir" "$meson_dir"

    meson setup "$meson_dir" "$mesa_dir" \
        --cross-file "$cross_file" \
        -Dbuildtype=release \
        -Dplatforms=windows \
        -Dgallium-drivers=zink \
        -Dvulkan-drivers= \
        -Dopengl=true \
        -Dgles1=disabled \
        -Dgles2=disabled \
        -Dglx=disabled \
        -Degl=disabled \
        -Dllvm=disabled \
        -Dshared-glapi=enabled \
        -Dzstd=disabled \
        -Dzlib=disabled \
        -Dbuild-tests=false >&2

    ninja -C "$meson_dir" -j "$jobs" \
        src/gallium/targets/wgl/libgallium_wgl.dll \
        src/gallium/targets/libgl-gdi/opengl32.dll >&2

    mkdir -p "$out_dir"
    # Clear any stale staged DLLs or manifest in out_dir without following symlinks.
    local stale
    shopt -s nullglob
    for stale in "$out_dir"/*.dll "$out_dir"/*.DLL "$out_dir/MANIFEST.sha256"; do
        rm -f "$stale"
    done
    shopt -u nullglob

    local -a staged_names=()
    local src_dll base dst_dll
    for src_dll in \
        "$meson_dir/src/gallium/targets/wgl/libgallium_wgl.dll" \
        "$meson_dir/src/gallium/targets/libgl-gdi/opengl32.dll"; do
        [ -f "$src_dll" ] || fail "expected build output missing: $src_dll"
        base=${src_dll##*/}
        dst_dll="$out_dir/$base"
        cp "$src_dll" "$dst_dll"
        chmod 0755 "$dst_dll"
        staged_names+=("$base")
    done

    # Stage any additional split WGL/Zink DLLs if Mesa produced them.
    shopt -s nullglob
    for src_dll in "$meson_dir"/src/gallium/targets/wgl/*.dll "$meson_dir"/src/gallium/targets/libgl-gdi/*.dll; do
        base=${src_dll##*/}
        case "$base" in
            opengl32.dll|libgallium_wgl.dll) continue ;;
        esac
        dst_dll="$out_dir/$base"
        cp "$src_dll" "$dst_dll"
        chmod 0755 "$dst_dll"
        staged_names+=("$base")
    done
    shopt -u nullglob

    if [ "$do_strip" -eq 1 ]; then
        local strip_bin="${cross_prefix}-strip"
        for base in "${staged_names[@]}"; do
            "$strip_bin" --strip-unneeded "$out_dir/$base"
        done
    fi

    write_manifest "$out_dir" "${staged_names[@]}"
    verify_staged_dir "$out_dir" "$cross_prefix"

    if [ "$auto_clean_build" -eq 1 ]; then
        rm -rf "$build_dir"
        trap - EXIT
    fi

    printf '%s\n' "$out_dir/MANIFEST.sha256"
}

main() {
    reject_retired_env

    local mesa_dir=${GARNET_MESA_SRC:-}
    local out_dir=''
    local build_dir=''
    local cross_prefix=${GARNET_MINGW_PREFIX:-x86_64-w64-mingw32}
    local jobs=''
    local do_strip=1
    local verify_dir=''
    local mesa_flag_set=0

    while [ "$#" -gt 0 ]; do
        case "$1" in
            --mesa-dir)
                [ "$#" -ge 2 ] || fail '--mesa-dir requires a path argument'
                mesa_dir=$2
                mesa_flag_set=1
                shift 2
                ;;
            --out-dir)
                [ "$#" -ge 2 ] || fail '--out-dir requires a path argument'
                out_dir=$2
                shift 2
                ;;
            --build-dir)
                [ "$#" -ge 2 ] || fail '--build-dir requires a path argument'
                build_dir=$2
                shift 2
                ;;
            --cross-prefix)
                [ "$#" -ge 2 ] || fail '--cross-prefix requires a target triple'
                cross_prefix=$2
                shift 2
                ;;
            --jobs)
                [ "$#" -ge 2 ] || fail '--jobs requires a positive integer'
                jobs=$2
                [[ "$jobs" =~ ^[1-9][0-9]*$ ]] || fail "invalid --jobs value: $jobs"
                shift 2
                ;;
            --no-strip)
                do_strip=0
                shift
                ;;
            --verify-only)
                [ "$#" -ge 2 ] || fail '--verify-only requires a directory argument'
                verify_dir=$2
                shift 2
                ;;
            -h|--help)
                usage
                exit 0
                ;;
            *)
                fail "unknown argument: $1"
                ;;
        esac
    done

    if [ -n "$verify_dir" ]; then
        [ "$mesa_flag_set" -eq 0 ] || fail '--verify-only cannot be combined with --mesa-dir'
        [ -z "$out_dir" ] || fail '--verify-only cannot be combined with --out-dir'
        [ -z "$build_dir" ] || fail '--verify-only cannot be combined with --build-dir'
        verify_staged_dir "$verify_dir" "$cross_prefix"
        exit 0
    fi

    [ -n "$mesa_dir" ] || fail 'Mesa source directory required (--mesa-dir <path> or GARNET_MESA_SRC)'
    [ -n "$out_dir" ] || fail 'output directory required (--out-dir <path>)'
    [ -n "$jobs" ] || jobs=$(default_jobs)

    build_and_stage "$mesa_dir" "$out_dir" "$build_dir" "$cross_prefix" "$jobs" "$do_strip"
}

main "$@"
