# Garnet Virtual RDNA 4 QEMU PCIe Device Plugin

`garnet_rdna4_qemu.c` provides a thin QEMU PCIe device wrapper around the modular virtual RDNA 4 hardware core in [`../rdna4/`](../rdna4/). See [`docs/rdna4/qemu-emu-testing.md`](../../../docs/rdna4/qemu-emu-testing.md) for the full testing and DMAR fault-injection guide.

## Devices Exposed

1. **`garnet-rdna4` (PCI Function 0)**:
   - Vendor `0x1002`, Device `0x7590` (Navi 44), `0x7550` (Navi 48 16 GiB), or `0x7551` (Navi 48 32 GiB Pro)
   - Device properties:
     - `sku=navi44-fullbar|navi44-smallbar|navi48-fullbar|navi48-smallbar|navi48-pro-fullbar|navi48-pro-smallbar` (split `sku=navi44|navi48|navi48-pro,bar=full|small` is also accepted)
     - `dmar-strict=on|off` (default `on`), `s3-vram-loss=on|off` (default `on`), `s3-vram-poison=<uint32>` (default `0xDEADBEEF`), `attach-default-sinks=on|off` (default `on`)
   - BAR0: VRAM aperture (64-bit prefetchable, 256 MiB / 16 GiB / 32 GiB with live PCIe ReBAR resize)
   - BAR2: Doorbell aperture (8 MiB, 64-bit prefetchable)
   - BAR5: MMIO register aperture (1 MiB, 32-bit)
   - Expansion ROM (`0x30`): 4 KiB synthetic AtomBIOS / VBIOS Option ROM with SKU-matched PCIR DID and valid 8-bit checksum
   - DMA: Routed via `pci_dma_rw` through the GPU PCIe `AddressSpace` (`intel-iommu` / VT-d) with fail-closed DMAR diagnostics and fault injection
   - Live QMP/HMP QOM properties (`qom-set` / `qom-get`): `hpd-event`, `s3-state`, `dmar-fault`, `dmar-status`

2. **`garnet-hdau` (Companion PCI Function 1)**:
   - Vendor `0x1002`, Device `0xAB40` (HD Audio controller), auto-paired with Function 0 `garnet-rdna4` on the same slot (fails closed if orphaned)
   - BAR0: 16 KiB Intel HDA register aperture
   - DMA: Routed via its own `PCIDevice` `AddressSpace` so `intel-iommu` enforces strict domain isolation between Function 0 and Function 1

## Standalone Linux ASan+UBSan Verification

```sh
make -C tools/emu/qemu CC=clang BUILD_DIR="${TMPDIR:-/tmp}/garnet-qemu-test" test
```

## Staging Into an Upstream QEMU Source Tree and Launching OVMF

```sh
# 1. Preview or stage files into an external QEMU checkout
bash tools/emu/qemu/integrate-qemu.sh --qemu-src /path/to/qemu --dry-run
bash tools/emu/qemu/integrate-qemu.sh --qemu-src /path/to/qemu --apply-meson

# 2. Preview or launch q35 + intel-iommu + OVMF smoke VM
bash tools/emu/qemu/launch-ovmf-smoke.sh --sku navi48-fullbar --dry-run
```

## Verification Status

- **Verified on Linux CI (no QEMU source tree required)**:
  - `make -C tools/emu/qemu CC=clang test` compiles `garnet_rdna4_qemu.c` against `qemu_ci_mock.h` + `tools/emu/rdna4/*.c` + `src/dcn41/dcn41_hdmi_frl.c` with `-Wall -Wextra -Werror -Wshadow -fsanitize=address,undefined` and passes all 7 smoke tests.
  - `make -C tools/emu/rdna4 CC=clang test` passes all core, multi-display stress, and topology matrix suites including `garnet_qemu_mock_selftest()`.
- **`UNTESTED` (requires upstream QEMU source tree and guest images)**:
  - Compiling `qemu-system-x86_64` with upstream QEMU `meson.build`.
  - Live OVMF/OpenCore PCI enumeration and macOS guest boot with `Garnet.kext` + `GarnetHDAU.kext` under QEMU `intel-iommu` and S3 suspend/resume.
