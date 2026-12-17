#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# launch-ovmf-smoke.sh: Reproducible QEMU x86_64 q35 + intel-iommu + OVMF/OpenCore
# smoke launcher for garnet-rdna4 (Func 0) and companion garnet-hdau (Func 1).
# Supports --dry-run on Linux CI hosts without a macOS disk image or patched QEMU.
set -euo pipefail

QEMU_BIN="${GARNET_QEMU_BIN:-qemu-system-x86_64}"
SKU="navi48-fullbar"
OVMF_CODE="${GARNET_OVMF_CODE:-}"
OVMF_VARS="${GARNET_OVMF_VARS:-}"
OPENCORE_IMG="${GARNET_OPENCORE_IMG:-}"
VM_DISK="${GARNET_VM_DISK:-}"
MEMORY_MB="8192"
CPUS="4"
QMP_SOCK="${TMPDIR:-/tmp}/garnet-qemu-qmp.sock"
DISPLAY_MODE="none"
USE_KVM="auto"
WITH_HDAU=1
DMAR_STRICT="on"
S3_VRAM_LOSS="on"
S3_VRAM_POISON="0xDEADBEEF"
ATTACH_SINKS="on"
DRY_RUN=0

usage() {
  cat <<'EOF'
Usage: launch-ovmf-smoke.sh [options]

Launches (or prints with --dry-run) a QEMU q35 virtual machine with:
  - intel-iommu (intremap=on, caching-mode=on, device-iotlb=on)
  - garnet-rdna4 PCIe GPU at Function 0 (multifunction=on)
  - garnet-hdau companion HD Audio (1002:ab40) at Function 1
  - OVMF UEFI firmware pflash + optional OpenCore ESP and guest disk
  - QMP control socket for live HPD, S3 D3cold, and DMAR fault injection

Options:
  --sku <PROFILE>       navi44-fullbar | navi44-smallbar | navi48-fullbar (default) |
                        navi48-smallbar | navi48-pro-fullbar | navi48-pro-smallbar
  --qemu-bin <PATH>     Path to QEMU binary built with garnet-rdna4
                        (default: GARNET_QEMU_BIN or qemu-system-x86_64)
  --ovmf-code <PATH>    Path to OVMF_CODE.fd (or set GARNET_OVMF_CODE)
  --ovmf-vars <PATH>    Path to writable OVMF_VARS.fd copy (or set GARNET_OVMF_VARS)
  --opencore-img <PATH> Optional OpenCore ESP image (or set GARNET_OPENCORE_IMG)
  --disk <PATH>         Optional guest OS disk image (or set GARNET_VM_DISK)
  --memory <MB>         Guest RAM in MiB (default: 8192)
  --cpus <N>            vCPU count (default: 4)
  --qmp-sock <PATH>     Unix socket path for QMP control
  --display <MODE>      QEMU -display value (default: none)
  --no-kvm              Force TCG emulation instead of KVM
  --no-hdau             Omit companion Function 1 garnet-hdau device
  --dmar-strict <on|off>
                        Enforce strict fail-closed DMA checks (default: on)
  --s3-vram-loss <on|off>
                        Evict and poison VRAM on D3cold/PMCSR reset (default: on)
  --s3-vram-poison <HEX>
                        32-bit VRAM poison pattern (default: 0xDEADBEEF)
  --no-default-sinks    Start with no attached virtual monitors
  --dry-run             Print the complete QEMU command and QMP examples, then exit 0
  -h, --help            Show this help text
EOF
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --sku)
      [ "$#" -ge 2 ] || { echo "error: --sku requires an argument" >&2; exit 2; }
      SKU="$2"
      shift 2
      ;;
    --qemu-bin)
      [ "$#" -ge 2 ] || { echo "error: --qemu-bin requires an argument" >&2; exit 2; }
      QEMU_BIN="$2"
      shift 2
      ;;
    --ovmf-code)
      [ "$#" -ge 2 ] || { echo "error: --ovmf-code requires an argument" >&2; exit 2; }
      OVMF_CODE="$2"
      shift 2
      ;;
    --ovmf-vars)
      [ "$#" -ge 2 ] || { echo "error: --ovmf-vars requires an argument" >&2; exit 2; }
      OVMF_VARS="$2"
      shift 2
      ;;
    --opencore-img)
      [ "$#" -ge 2 ] || { echo "error: --opencore-img requires an argument" >&2; exit 2; }
      OPENCORE_IMG="$2"
      shift 2
      ;;
    --disk)
      [ "$#" -ge 2 ] || { echo "error: --disk requires an argument" >&2; exit 2; }
      VM_DISK="$2"
      shift 2
      ;;
    --memory)
      [ "$#" -ge 2 ] || { echo "error: --memory requires an argument" >&2; exit 2; }
      MEMORY_MB="$2"
      shift 2
      ;;
    --cpus)
      [ "$#" -ge 2 ] || { echo "error: --cpus requires an argument" >&2; exit 2; }
      CPUS="$2"
      shift 2
      ;;
    --qmp-sock)
      [ "$#" -ge 2 ] || { echo "error: --qmp-sock requires an argument" >&2; exit 2; }
      QMP_SOCK="$2"
      shift 2
      ;;
    --display)
      [ "$#" -ge 2 ] || { echo "error: --display requires an argument" >&2; exit 2; }
      DISPLAY_MODE="$2"
      shift 2
      ;;
    --no-kvm)
      USE_KVM="off"
      shift
      ;;
    --no-hdau)
      WITH_HDAU=0
      shift
      ;;
    --dmar-strict)
      [ "$#" -ge 2 ] || { echo "error: --dmar-strict requires 'on' or 'off'" >&2; exit 2; }
      DMAR_STRICT="$2"
      shift 2
      ;;
    --s3-vram-loss)
      [ "$#" -ge 2 ] || { echo "error: --s3-vram-loss requires 'on' or 'off'" >&2; exit 2; }
      S3_VRAM_LOSS="$2"
      shift 2
      ;;
    --s3-vram-poison)
      [ "$#" -ge 2 ] || { echo "error: --s3-vram-poison requires a 32-bit hex value" >&2; exit 2; }
      S3_VRAM_POISON="$2"
      shift 2
      ;;
    --no-default-sinks)
      ATTACH_SINKS="off"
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

case "$SKU" in
  navi44-fullbar|navi44-smallbar|navi48-fullbar|navi48-smallbar|navi48-pro-fullbar|navi48-pro-smallbar) ;;
  *)
    echo "error: unsupported --sku '$SKU'" >&2
    exit 2
    ;;
esac

case "$DMAR_STRICT" in
  on|off) ;;
  *) echo "error: --dmar-strict must be 'on' or 'off'" >&2; exit 2 ;;
esac

case "$S3_VRAM_LOSS" in
  on|off) ;;
  *) echo "error: --s3-vram-loss must be 'on' or 'off'" >&2; exit 2 ;;
esac

if ! [[ "$MEMORY_MB" =~ ^[0-9]+$ ]] || [ "$MEMORY_MB" -lt 512 ]; then
  echo "error: --memory must be an integer >= 512" >&2
  exit 2
fi
if ! [[ "$CPUS" =~ ^[0-9]+$ ]] || [ "$CPUS" -lt 1 ]; then
  echo "error: --cpus must be an integer >= 1" >&2
  exit 2
fi

# Opportunistically locate standard Linux OVMF firmware if not provided via flag/env.
if [ -z "$OVMF_CODE" ]; then
  for cand in \
    /run/libvirt/nix-ovmf/OVMF_CODE.fd \
    /usr/share/OVMF/OVMF_CODE_4M.fd \
    /usr/share/OVMF/OVMF_CODE.fd \
    /usr/share/edk2/ovmf/OVMF_CODE.fd \
    /usr/share/qemu/OVMF_CODE.fd; do
    if [ -f "$cand" ]; then
      OVMF_CODE="$cand"
      break
    fi
  done
fi

if [ -z "$OVMF_CODE" ]; then
  if [ "$DRY_RUN" -eq 1 ]; then
    OVMF_CODE="/path/to/OVMF_CODE.fd"
  else
    echo "error: OVMF_CODE.fd not found; pass --ovmf-code <PATH> or set GARNET_OVMF_CODE" >&2
    exit 1
  fi
fi

if [ -z "$OVMF_VARS" ]; then
  if [ "$DRY_RUN" -eq 1 ]; then
    OVMF_VARS="${TMPDIR:-/tmp}/garnet-OVMF_VARS.fd"
  else
    echo "error: writable OVMF_VARS.fd required; pass --ovmf-vars <PATH> or set GARNET_OVMF_VARS" >&2
    exit 1
  fi
fi

ACCEL="tcg"
CPU_MODEL="Haswell-noTSX,vendor=GenuineIntel,+invtsc"
if [ "$USE_KVM" = "auto" ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
  ACCEL="kvm"
  CPU_MODEL="host,kvm=on,+invtsc"
fi

# 64-bit PCIe root-port pref64 window must fit Full-BAR (16/32 GiB) cleanly.
PREF64_RESERVE="32G"
if [[ "$SKU" == *pro-fullbar ]]; then
  PREF64_RESERVE="64G"
elif [[ "$SKU" == *smallbar ]]; then
  PREF64_RESERVE="512M"
fi

GPU_DEV="garnet-rdna4,id=gpu0,bus=rp0,addr=00.0,multifunction=on,sku=${SKU}"
GPU_DEV+=",dmar-strict=${DMAR_STRICT},s3-vram-loss=${S3_VRAM_LOSS}"
GPU_DEV+=",s3-vram-poison=${S3_VRAM_POISON},attach-default-sinks=${ATTACH_SINKS}"

CMD=(
  "$QEMU_BIN"
  -name "garnet-rdna4-smoke-${SKU}"
  -machine "q35,accel=${ACCEL},kernel-irqchip=split"
  -cpu "$CPU_MODEL"
  -smp "$CPUS"
  -m "${MEMORY_MB}M"
  -global "ICH9-LPC.disable_s3=0"
  -drive "if=pflash,format=raw,readonly=on,file=${OVMF_CODE}"
  -drive "if=pflash,format=raw,file=${OVMF_VARS}"
  -device "intel-iommu,intremap=on,caching-mode=on,device-iotlb=on"
  -device "pcie-root-port,id=rp0,chassis=1,slot=1,pref64-reserve=${PREF64_RESERVE}"
  -device "$GPU_DEV"
)

if [ "$WITH_HDAU" -eq 1 ]; then
  CMD+=(-device "garnet-hdau,id=hdau0,bus=rp0,addr=00.1")
fi

if [ -n "$OPENCORE_IMG" ]; then
  CMD+=(
    -device "ich9-ahci,id=sata"
    -drive "id=opencore,if=none,format=raw,file=${OPENCORE_IMG}"
    -device "ide-hd,bus=sata.0,drive=opencore,bootindex=1"
  )
fi

if [ -n "$VM_DISK" ]; then
  if [ -z "$OPENCORE_IMG" ]; then
    CMD+=(-device "ich9-ahci,id=sata")
  fi
  CMD+=(
    -drive "id=guestdisk,if=none,file=${VM_DISK}"
    -device "ide-hd,bus=sata.1,drive=guestdisk,bootindex=2"
  )
fi

CMD+=(
  -qmp "unix:${QMP_SOCK},server=on,wait=off"
  -serial stdio
  -display "$DISPLAY_MODE"
)

print_shell_arg() {
  local arg="$1"
  if [[ "$arg" =~ ^[A-Za-z0-9_./:=,+@%-]+$ ]]; then
    printf '%s' "$arg"
  else
    printf '%q' "$arg"
  fi
}

if [ "$DRY_RUN" -eq 1 ]; then
  echo "# Garnet RDNA 4 QEMU OVMF + intel-iommu smoke command (dry-run)"
  for i in "${!CMD[@]}"; do
    if [ "$i" -gt 0 ]; then
      printf ' '
    fi
    print_shell_arg "${CMD[$i]}"
  done
  printf '\n\n'
  cat <<EOF
# Live QMP triggers once QEMU is running (send over unix:${QMP_SOCK}):
#   1. Inject single-shot DMAR fault on Domain 0:
#      {"execute":"qmp_capabilities"}
#      {"execute":"qom-set","arguments":{"path":"/machine/peripheral/gpu0","property":"dmar-fault","value":"domain=0,dir=rw,count=1,kind=unmapped"}}
#   2. Read DMAR fault counters and last trapped IOVA:
#      {"execute":"qom-get","arguments":{"path":"/machine/peripheral/gpu0","property":"dmar-status"}}
#   3. Simulate live DisplayPort unplug / replug HPD IRQ:
#      {"execute":"qom-set","arguments":{"path":"/machine/peripheral/gpu0","property":"hpd-event","value":"port=0,connected=0"}}
#      {"execute":"qom-set","arguments":{"path":"/machine/peripheral/gpu0","property":"hpd-event","value":"port=0,connected=1"}}
#   4. Simulate ACPI S3 D3cold VRAM eviction + cold D0 resume:
#      {"execute":"qom-set","arguments":{"path":"/machine/peripheral/gpu0","property":"s3-state","value":"d3cold"}}
#      {"execute":"qom-set","arguments":{"path":"/machine/peripheral/gpu0","property":"s3-state","value":"d0"}}
EOF
  exit 0
fi

if ! command -v "$QEMU_BIN" >/dev/null 2>&1; then
  echo "error: QEMU binary '$QEMU_BIN' not found in PATH" >&2
  exit 1
fi

if ! "$QEMU_BIN" -device help 2>/dev/null | grep -q 'garnet-rdna4'; then
  echo "error: '$QEMU_BIN' does not include the 'garnet-rdna4' PCIe device." >&2
  echo "hint: build QEMU with tools/emu/qemu/integrate-qemu.sh first, or pass --dry-run." >&2
  exit 1
fi

for req_file in "$OVMF_CODE" "$OVMF_VARS"; do
  if [ ! -f "$req_file" ]; then
    echo "error: required firmware file not found: $req_file" >&2
    exit 1
  fi
done
if [ -n "$OPENCORE_IMG" ] && [ ! -f "$OPENCORE_IMG" ]; then
  echo "error: OpenCore image not found: $OPENCORE_IMG" >&2
  exit 1
fi
if [ -n "$VM_DISK" ] && [ ! -f "$VM_DISK" ]; then
  echo "error: guest disk image not found: $VM_DISK" >&2
  exit 1
fi

exec "${CMD[@]}"
