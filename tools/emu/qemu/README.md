# Garnet Virtual RDNA 4 QEMU PCIe Device Plugin

`garnet_rdna4_qemu.c` provides a thin, standard QEMU PCIe device wrapper around
the modular pure-C virtual RDNA 4 hardware core in [`../rdna4/`](../rdna4/).

## Devices Exposed

1. **`garnet-rdna4` (PCI Function 0)**:
   - Vendor `0x1002`, Device `0x7590` (`navi44`), `0x7550` (`navi48`), or `0x7551` (`navi48-pro`)
   - Properties:
     - `sku=navi44|navi48|navi48-pro`
     - `bar=full|small` (`full` = 16/32 GiB ReBAR; `small` = 256 MiB Small-BAR)
   - BAR0: VRAM aperture (64-bit prefetchable)
   - BAR2: Doorbell aperture (8 MiB, 64-bit prefetchable)
   - BAR5: MMIO register aperture (1 MiB, 32-bit)
   - DMA: Routed via `pci_dma_rw` through the GPU PCIe `AddressSpace` (compatible with `intel-iommu` / VT-d)

2. **`garnet-hdau` (Companion PCI Function 1)**:
   - Vendor `0x1002`, Device `0xAB40` (HD Audio controller)
   - BAR0: 16 KiB Intel HDA register aperture
   - DMA: Routed via its own `PCIDevice` `AddressSpace` so `intel-iommu` enforces strict domain isolation between Function 0 and Function 1

## Building Inside a QEMU Source Tree

1. Copy or symlink `tools/emu/rdna4/*.{h,c}` and `tools/emu/qemu/garnet_rdna4_qemu.c` into QEMU's `hw/display/garnet_rdna4/`.
2. Add the sources to `hw/display/meson.build`:
   ```meson
   system_ss.add(files(
     'garnet_rdna4/rdna4_pci_rom.c',
     'garnet_rdna4/rdna4_psp_smu.c',
     'garnet_rdna4/rdna4_gmc_iommu.c',
     'garnet_rdna4/rdna4_mes_ring.c',
     'garnet_rdna4/rdna4_dcn4.c',
     'garnet_rdna4/rdna4_vcn5_hdau.c',
     'garnet_rdna4/rdna4_emu_device.c',
     'garnet_rdna4/garnet_rdna4_qemu.c',
   ))
   ```
3. Launch QEMU with `intel-iommu` and both functions on one multifunction slot:
   ```sh
   qemu-system-x86_64 \
     -machine q35,kernel-irqchip=split \
     -device intel-iommu,intremap=on,caching-mode=on \
     -device pcie-root-port,id=rp0,slot=1 \
     -device garnet-rdna4,bus=rp0,addr=00.0,multifunction=on,sku=navi48,bar=full \
     -device garnet-hdau,bus=rp0,addr=00.1
   ```

## CI Verification Status

- **Verified on Linux CI (no QEMU tree required)**:
  - `make -C tools/emu/rdna4 CC=clang test` compiles `garnet_rdna4_qemu.c` with `-DGARNET_QEMU_CI_MOCK -Wall -Wextra -Werror -fsanitize=address,undefined` and executes `garnet_qemu_mock_selftest()`.
- **Pending full QEMU source tree + macOS VM image**:
  - Linking against upstream QEMU `meson.build` (`qemu-system-x86_64`).
  - Live macOS guest boot with `Garnet.kext` + `GarnetHDAU.kext` under QEMU `intel-iommu` and live S3 VM suspend/resume verification.
