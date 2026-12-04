#!/bin/bash
# Offline flag and fail-closed contract tests for v0.3.0 optimization scripts.
set -euo pipefail
source_dir=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$source_dir/../../.." && pwd -P)
if [ -z "${TMPDIR:-}" ]; then
    TMPDIR="$repo/temp/scratch"
    mkdir -p "$TMPDIR"
    export TMPDIR
fi
work=$(mktemp -d "${TMPDIR%/}/garnet-build-opt-test.XXXXXXXX")
trap 'rm -rf "$work"' EXIT

# Fake rustc sysroot with and without llvm-profdata
sysroot_ok="$work/sysroot-ok"
mkdir -p "$sysroot_ok/lib/rustlib/x86_64-apple-darwin/bin"
printf '#!/bin/sh\nexit 0\n' > "$sysroot_ok/lib/rustlib/x86_64-apple-darwin/bin/llvm-profdata"
chmod 755 "$sysroot_ok/lib/rustlib/x86_64-apple-darwin/bin/llvm-profdata"
sysroot_empty="$work/sysroot-empty"
mkdir -p "$sysroot_empty"

out_dir="$work/out"
pgo_dir="$work/pgo"
mkdir -p "$out_dir" "$pgo_dir"

# 1. build-xlate.sh default optimized flags (ThinLTO preserves multi-CGU parallelism)
out=$(GARNET_DRY_RUN=1 GARNET_HOST_RAM_GIB=32 bash "$repo/tools/rdna4/build-xlate.sh" "$work/m2v" "$out_dir")
grep -Fq 'GARNET_OPT_BASELINE=0' <<< "$out"
grep -Fq 'GARNET_LTO_MODE=thin' <<< "$out"
grep -Fq 'CARGO_TARGET_X86_64_APPLE_DARWIN_RUSTFLAGS=-C target-cpu=x86-64-v3 -C link-arg=-Wl,-dead_strip' <<< "$out"
grep -Fq 'CARGO_PROFILE_RELEASE_CODEGEN_UNITS=default' <<< "$out"
grep -Fq 'CARGO_PROFILE_RELEASE_PANIC=unwind' <<< "$out"

# 2. build-xlate.sh GARNET_OPT_BASELINE=1 disables x86-64-v3, LTO, and PGO
out=$(GARNET_DRY_RUN=1 GARNET_OPT_BASELINE=1 GARNET_LTO_MODE=fat GARNET_PGO=use \
    bash "$repo/tools/rdna4/build-xlate.sh" "$work/m2v" "$out_dir")
grep -Fq 'GARNET_OPT_BASELINE=1' <<< "$out"
grep -Fq 'GARNET_LTO_MODE=off' <<< "$out"
grep -Fq 'GARNET_PGO=off' <<< "$out"
! grep -Fq 'target-cpu=x86-64-v3' <<< "$out"
grep -Fq 'CARGO_PROFILE_RELEASE_PANIC=unwind' <<< "$out"

# 3. build-xlate.sh auto-caps GARNET_LTO_MODE=fat to thin when host RAM < 24 GiB
out=$(GARNET_DRY_RUN=1 GARNET_LTO_MODE=fat GARNET_HOST_RAM_GIB=16 \
    bash "$repo/tools/rdna4/build-xlate.sh" "$work/m2v" "$out_dir" 2>&1)
grep -Fq 'GARNET_LTO_MODE=thin' <<< "$out"
grep -Fq 'capping GARNET_LTO_MODE=fat to thin' <<< "$out"

# 4. build-xlate.sh keeps fat LTO + CGU=1 when host RAM >= 24 GiB
out=$(GARNET_DRY_RUN=1 GARNET_LTO_MODE=fat GARNET_HOST_RAM_GIB=32 \
    bash "$repo/tools/rdna4/build-xlate.sh" "$work/m2v" "$out_dir")
grep -Fq 'GARNET_LTO_MODE=fat' <<< "$out"
grep -Fq 'CARGO_PROFILE_RELEASE_CODEGEN_UNITS=1' <<< "$out"

# 5. build-xlate.sh GARNET_PGO=use fails closed when xlate.profdata is missing
if GARNET_DRY_RUN=1 GARNET_PGO=use GARNET_PGO_DIR="$pgo_dir" \
   GARNET_RUSTC_SYSROOT_OVERRIDE="$sysroot_ok" \
   bash "$repo/tools/rdna4/build-xlate.sh" "$work/m2v" "$out_dir" >"$work/err" 2>&1; then
    echo "FAIL: GARNET_PGO=use with missing xlate.profdata unexpectedly succeeded" >&2
    exit 1
fi
grep -Fq 'xlate.profdata' "$work/err"

# 6. build-xlate.sh GARNET_PGO=generate fails closed when rustc llvm-tools is absent
if GARNET_DRY_RUN=1 GARNET_PGO=generate GARNET_PGO_DIR="$pgo_dir" \
   GARNET_RUSTC_SYSROOT_OVERRIDE="$sysroot_empty" \
   bash "$repo/tools/rdna4/build-xlate.sh" "$work/m2v" "$out_dir" >"$work/err" 2>&1; then
    echo "FAIL: GARNET_PGO=generate without rustc llvm-profdata unexpectedly succeeded" >&2
    exit 1
fi
grep -Fq 'rustup component add llvm-tools' "$work/err"

# 7. build-xlate.sh GARNET_PGO=use passes when profdata + rustc llvm-profdata exist
printf 'profdata-stub\n' > "$pgo_dir/xlate.profdata"
out=$(GARNET_DRY_RUN=1 GARNET_PGO=use GARNET_PGO_DIR="$pgo_dir" \
    GARNET_RUSTC_SYSROOT_OVERRIDE="$sysroot_ok" \
    bash "$repo/tools/rdna4/build-xlate.sh" "$work/m2v" "$out_dir")
grep -Fq "profile-use=$pgo_dir/xlate.profdata" <<< "$out"
grep -Fq "LLVM_PROFDATA=$sysroot_ok/lib/rustlib/x86_64-apple-darwin/bin/llvm-profdata" <<< "$out"

# 8. train-pgo-xlate.sh dry-run uses sysroot llvm-profdata and fails closed if absent
out=$(GARNET_RUSTC_SYSROOT_OVERRIDE="$sysroot_ok" \
    bash "$repo/tools/rdna4/train-pgo-xlate.sh" --dry-run "$work/m2v" "$out_dir")
grep -Fq "LLVM_PROFDATA=$sysroot_ok/lib/rustlib/x86_64-apple-darwin/bin/llvm-profdata" <<< "$out"
if GARNET_RUSTC_SYSROOT_OVERRIDE="$sysroot_empty" \
   bash "$repo/tools/rdna4/train-pgo-xlate.sh" --dry-run "$work/m2v" "$out_dir" >"$work/err" 2>&1; then
    echo "FAIL: train-pgo-xlate.sh without rustc llvm-profdata unexpectedly succeeded" >&2
    exit 1
fi

# 9. GarnetMetal build.sh gates -march=x86-64-v3 strictly to x86_64, keeps -O3 core-only, -O2 ObjC, -gline-tables-only for dSYM, dead_strip OFF
out=$(GARNET_DRY_RUN=1 BUILD_ARM64_SANITY=1 GARNET_METAL_OUT="$out_dir/metal" \
    bash "$repo/src/garnet-metal/build.sh")
grep -Fq 'ARCH=x86_64 BASELINE=0 CORE_OPT=-O3 OBJC_OPT=-O2 DEBUG_INFO=-gline-tables-only MARCH=-march=x86-64-v3 LTO_COMPILE=-flto=thin' <<< "$out"
grep -Fq 'DEAD_STRIP=off' <<< "$out"
grep -Fq 'ARCH=arm64 BASELINE=0 CORE_OPT=-O3 OBJC_OPT=-O2 DEBUG_INFO=-gline-tables-only MARCH=none LTO_COMPILE=-flto=thin' <<< "$out"

out=$(GARNET_DRY_RUN=1 GARNET_OPT_BASELINE=1 GARNET_METAL_OUT="$out_dir/metal" \
    bash "$repo/src/garnet-metal/build.sh")
grep -Fq 'ARCH=x86_64 BASELINE=1 CORE_OPT=-O2 OBJC_OPT=-O2 DEBUG_INFO=-gline-tables-only MARCH=none LTO_COMPILE=none LTO_LINK=none DEAD_STRIP=off' <<< "$out"

# 10. build-radv.sh sets -march=x86-64-v3 (omitted in baseline), NEVER enables -Db_lto=true
out=$(GARNET_DRY_RUN=1 bash "$repo/tools/rdna4/build-radv.sh" "$work/mesa" "$out_dir/radv")
grep -Fq "MESON_LTO=disabled" <<< "$out"
grep -Fq -- "-Dc_args=['-march=x86-64-v3']" <<< "$out"
grep -Fq -- "-Dcpp_args=['-march=x86-64-v3']" <<< "$out"
! grep -Fq 'b_lto' <<< "$out"

out=$(GARNET_DRY_RUN=1 GARNET_OPT_BASELINE=1 bash "$repo/tools/rdna4/build-radv.sh" "$work/mesa" "$out_dir/radv")
grep -Fq 'MESON_OPT_ARGS=none' <<< "$out"

# 11. build-native-tools.sh honors GARNET_OPT_BASELINE=0 vs 1
out=$(GARNET_DRY_RUN=1 bash "$repo/tools/rdna4/build-native-tools.sh" "$out_dir/tools")
grep -Fq -- '-march=x86-64-v3 -flto=thin -Wl,-cache_path_lto,' <<< "$out"
out=$(GARNET_DRY_RUN=1 GARNET_OPT_BASELINE=1 bash "$repo/tools/rdna4/build-native-tools.sh" "$out_dir/tools")
grep -Fq 'LTO_MODE=off' <<< "$out"
! grep -Fq 'x86-64-v3' <<< "$out"

# 12. GarnetMetal build.sh fails closed if only one of GARNET_FFX_SDK / GARNET_FSR3_SHADERS is set
if GARNET_DRY_RUN=1 GARNET_FFX_SDK="$work/ffx" GARNET_METAL_OUT="$out_dir/metal" \
   bash "$repo/src/garnet-metal/build.sh" >"$work/err" 2>&1; then
    echo "FAIL: GarnetMetal build.sh with only GARNET_FFX_SDK unexpectedly succeeded" >&2
    exit 1
fi
grep -Fq 'GARNET_FSR3_SHADERS' "$work/err"

printf 'BUILD_OPT_FLAGS_TEST PASS (12 cases)\n'
