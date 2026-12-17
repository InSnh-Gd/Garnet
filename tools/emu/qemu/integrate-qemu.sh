#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# integrate-qemu.sh: Stage the Garnet RDNA 4 virtual PCIe device wrapper
# (garnet_rdna4_qemu.c) and its hardware core (tools/emu/rdna4/ +
# src/dcn41/dcn41_hdmi_frl.{h,c}) into an out-of-tree QEMU source checkout.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/../../.." && pwd)

QEMU_SRC="${GARNET_QEMU_SRC:-}"
MODE="copy"
DRY_RUN=0
APPLY_MESON=0
UNINSTALL=0

usage() {
  cat <<'EOF'
Usage: integrate-qemu.sh --qemu-src <DIR> [options]

Stages Garnet's RDNA 4 PCIe device plugin (garnet-rdna4 + garnet-hdau) into
an external QEMU source tree at <DIR>/hw/display/garnet_rdna4/.

Options:
  --qemu-src <DIR>  Target QEMU source tree (or set GARNET_QEMU_SRC)
  --mode <copy|symlink>
                    Copy files (default, reproducible) or symlink them
  --apply-meson     Idempotently add the guarded build block to
                    hw/display/meson.build and hw/display/Kconfig
  --uninstall       Remove staged hw/display/garnet_rdna4/ and guarded blocks
  --dry-run         Print planned staging actions and build snippets only
  -h, --help        Show this help text
EOF
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --qemu-src)
      [ "$#" -ge 2 ] || { echo "error: --qemu-src requires an argument" >&2; exit 2; }
      QEMU_SRC="$2"
      shift 2
      ;;
    --mode)
      [ "$#" -ge 2 ] || { echo "error: --mode requires 'copy' or 'symlink'" >&2; exit 2; }
      MODE="$2"
      shift 2
      ;;
    --apply-meson)
      APPLY_MESON=1
      shift
      ;;
    --uninstall)
      UNINSTALL=1
      shift
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "error: unknown option '$1'" >&2
      usage >&2
      exit 2
      ;;
  esac
done

case "$MODE" in
  copy|symlink) ;;
  *)
    echo "error: invalid --mode '$MODE' (expected 'copy' or 'symlink')" >&2
    exit 2
    ;;
esac

if [ -z "$QEMU_SRC" ]; then
  echo "error: --qemu-src <DIR> (or GARNET_QEMU_SRC) is required" >&2
  exit 2
fi

if [ "$DRY_RUN" -eq 0 ] && [ ! -d "$QEMU_SRC/hw/display" ]; then
  echo "error: '$QEMU_SRC/hw/display' not found (is --qemu-src a valid QEMU source tree?)" >&2
  exit 1
fi

STAGE_DIR="$QEMU_SRC/hw/display/garnet_rdna4"
MESON_FILE="$QEMU_SRC/hw/display/meson.build"
KCONFIG_FILE="$QEMU_SRC/hw/display/Kconfig"
BEGIN_MARKER="# BEGIN GARNET_RDNA4"
END_MARKER="# END GARNET_RDNA4"

# Detect QEMU version compatibility macros when <QEMU_SRC>/VERSION exists.
QEMU_VER="unknown"
EXTRA_CFLAGS=()
if [ -f "$QEMU_SRC/VERSION" ]; then
  QEMU_VER=$(head -n 1 "$QEMU_SRC/VERSION" | tr -d '[:space:]')
  if [[ "$QEMU_VER" =~ ^([0-9]+)\.([0-9]+) ]]; then
    q_maj="${BASH_REMATCH[1]}"
    q_min="${BASH_REMATCH[2]}"
    if [ "$q_maj" -lt 9 ] || { [ "$q_maj" -eq 9 ] && [ "$q_min" -lt 1 ]; }; then
      EXTRA_CFLAGS+=("-DGARNET_QEMU_PRE_91")
    fi
    if [ "$q_maj" -lt 9 ] || { [ "$q_maj" -eq 9 ] && [ "$q_min" -lt 2 ]; }; then
      EXTRA_CFLAGS+=("-DGARNET_QEMU_PRE_92")
    fi
    if [ "$q_maj" -lt 10 ]; then
      EXTRA_CFLAGS+=("-DGARNET_QEMU_PRE_10")
    fi
  fi
fi

# Exact source file list staged into hw/display/garnet_rdna4/ (excludes CI mocks/tests).
STAGE_FILES=(
  "$REPO_ROOT/tools/emu/rdna4/rdna4_emu_types.h"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_pci_rom.h"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_pci_rom.c"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_psp_smu.h"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_psp_smu.c"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_gmc_iommu.h"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_gmc_iommu.c"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_mes_ring.h"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_mes_ring.c"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_dcn4.h"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_dcn4.c"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_vcn5_hdau.h"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_vcn5_hdau.c"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_emu_device.h"
  "$REPO_ROOT/tools/emu/rdna4/rdna4_emu_device.c"
  "$REPO_ROOT/src/dcn41/dcn41_hdmi_frl.h"
  "$REPO_ROOT/src/dcn41/dcn41_hdmi_frl.c"
  "$REPO_ROOT/tools/emu/qemu/garnet_rdna4_qemu.c"
)

for src in "${STAGE_FILES[@]}"; do
  if [ ! -f "$src" ]; then
    echo "error: required source file missing: $src" >&2
    exit 1
  fi
done

render_meson_snippet() {
  cat <<EOF
$BEGIN_MARKER
system_ss.add(when: 'CONFIG_GARNET_RDNA4', if_true: files(
  'garnet_rdna4/dcn41_hdmi_frl.c',
  'garnet_rdna4/rdna4_pci_rom.c',
  'garnet_rdna4/rdna4_psp_smu.c',
  'garnet_rdna4/rdna4_gmc_iommu.c',
  'garnet_rdna4/rdna4_mes_ring.c',
  'garnet_rdna4/rdna4_dcn4.c',
  'garnet_rdna4/rdna4_vcn5_hdau.c',
  'garnet_rdna4/rdna4_emu_device.c',
  'garnet_rdna4/garnet_rdna4_qemu.c',
))
$END_MARKER
EOF
}

render_kconfig_snippet() {
  cat <<EOF
$BEGIN_MARKER
config GARNET_RDNA4
    bool
    default y
    depends on PCI && PCI_EXPRESS
$END_MARKER
EOF
}

strip_guarded_block() {
  local target="$1"
  [ -f "$target" ] || return 0
  if ! grep -Fq "$BEGIN_MARKER" "$target"; then
    return 0
  fi
  local tmp="${target}.garnet-tmp.$$"
  awk -v start="$BEGIN_MARKER" -v stop="$END_MARKER" '
    $0 == start { skip = 1; next }
    $0 == stop  { skip = 0; next }
    !skip { print }
  ' "$target" > "$tmp"
  mv "$tmp" "$target"
}

if [ "$UNINSTALL" -eq 1 ]; then
  if [ "$DRY_RUN" -eq 1 ]; then
    echo "[dry-run] Would remove directory: $STAGE_DIR"
    echo "[dry-run] Would remove guarded GARNET_RDNA4 block from: $MESON_FILE"
    echo "[dry-run] Would remove guarded GARNET_RDNA4 block from: $KCONFIG_FILE"
    exit 0
  fi
  rm -rf "$STAGE_DIR"
  strip_guarded_block "$MESON_FILE"
  strip_guarded_block "$KCONFIG_FILE"
  echo "Removed Garnet RDNA 4 QEMU plugin staging from $QEMU_SRC"
  exit 0
fi

echo "=== Garnet RDNA 4 QEMU Integration ==="
echo "QEMU source tree : $QEMU_SRC (VERSION: $QEMU_VER)"
echo "Staging directory: $STAGE_DIR (mode: $MODE)"
echo "Files to stage   : ${#STAGE_FILES[@]}"
if [ "${#EXTRA_CFLAGS[@]}" -gt 0 ]; then
  echo "Compat C flags   : ${EXTRA_CFLAGS[*]} (pass via --extra-cflags when configuring QEMU)"
fi

if [ "$DRY_RUN" -eq 1 ]; then
  for src in "${STAGE_FILES[@]}"; do
    base=$(basename "$src")
    echo "[dry-run] $MODE $src -> $STAGE_DIR/$base"
  done
  echo ""
  echo "=== hw/display/meson.build snippet ==="
  render_meson_snippet
  echo ""
  echo "=== hw/display/Kconfig snippet ==="
  render_kconfig_snippet
else
  mkdir -p "$STAGE_DIR"
  for src in "${STAGE_FILES[@]}"; do
    base=$(basename "$src")
    dst="$STAGE_DIR/$base"
    if [ "$MODE" = "symlink" ]; then
      ln -sfn "$src" "$dst"
    else
      cp -f "$src" "$dst"
    fi
  done
  echo "Staged ${#STAGE_FILES[@]} files into $STAGE_DIR"

  if [ "$APPLY_MESON" -eq 1 ]; then
    if [ ! -f "$MESON_FILE" ] || [ ! -f "$KCONFIG_FILE" ]; then
      echo "error: expected $MESON_FILE and $KCONFIG_FILE for --apply-meson" >&2
      exit 1
    fi
    if ! grep -Fq "$BEGIN_MARKER" "$MESON_FILE"; then
      printf '\n' >> "$MESON_FILE"
      render_meson_snippet >> "$MESON_FILE"
      echo "Updated $MESON_FILE"
    else
      echo "Skipped $MESON_FILE (already contains GARNET_RDNA4 block)"
    fi
    if ! grep -Fq "$BEGIN_MARKER" "$KCONFIG_FILE"; then
      printf '\n' >> "$KCONFIG_FILE"
      render_kconfig_snippet >> "$KCONFIG_FILE"
      echo "Updated $KCONFIG_FILE"
    else
      echo "Skipped $KCONFIG_FILE (already contains GARNET_RDNA4 block)"
    fi
  else
    echo ""
    echo "Next step: re-run with --apply-meson or manually add the snippets below."
    echo ""
    echo "=== hw/display/meson.build snippet ==="
    render_meson_snippet
    echo ""
    echo "=== hw/display/Kconfig snippet ==="
    render_kconfig_snippet
  fi
fi

echo ""
echo "=== Out-of-tree QEMU build commands ==="
extra_flag_arg=""
if [ "${#EXTRA_CFLAGS[@]}" -gt 0 ]; then
  extra_flag_arg=" --extra-cflags=\"${EXTRA_CFLAGS[*]}\""
fi
echo "  mkdir -p \"\$QEMU_BUILD\" && cd \"\$QEMU_BUILD\""
echo "  \"$QEMU_SRC/configure\" --target-list=x86_64-softmmu --enable-kvm$extra_flag_arg"
echo "  ninja qemu-system-x86_64"
echo "  ./qemu-system-x86_64 -device help | grep garnet"
