# Virtual RDNA 4 and QEMU PCIe Emulation Testing

> **Verification Status**:
> - **Verified on Linux CI (Clang ASan+UBSan, `-Wall -Wextra -Werror -Wshadow`)**:
>   - Mode-A in-process virtual RDNA 4 core suite (`make -C tools/emu/rdna4 test`): 14/14 core hardware tests, 12/12 multi-display stress tests, and 157 heterogeneous display topology combinations.
>   - Mode-B standalone QEMU PCIe device wrapper suite (`make -C tools/emu/qemu test`): 7/7 tests covering all 6 SKU/BAR profiles, BAR0/BAR2/BAR5/ROM sizing probes, AtomBIOS Option ROM verification, companion Function 1 `GarnetHDAU` (`1002:ab40`) isolation, `intel-iommu` multi-domain DMAR traps and post-unmap UAF detection, QOM DMAR fault injection, PCI PMCSR and QOM S3 D3cold->D0 VRAM eviction, and live QOM HPD hotplug triggers.
>   - Helper scripts (`tools/emu/qemu/integrate-qemu.sh` and `tools/emu/qemu/launch-ovmf-smoke.sh`): `bash -n` syntax validation and Linux `--dry-run` / staging verification.
> - **`UNTESTED` (not built or booted in CI)**:
>   - Full upstream QEMU binary compilation (`qemu-system-x86_64` linked with `garnet_rdna4_qemu.c` inside a full QEMU source tree).
>   - Live OVMF and OpenCore UEFI PCIe enumeration against a compiled QEMU binary.
>   - Live macOS guest boot with `Garnet.kext` and `GarnetHDAU.kext` under QEMU `intel-iommu` (`AppleVTD`) and live guest S3 suspend/resume.

## 1. Mode-A vs Mode-B architecture

Garnet maintains two layers of RDNA 4 hardware emulation that share the same C hardware model under `tools/emu/rdna4/`:

| Aspect | Mode-A (`tools/emu/rdna4/`) | Mode-B (`tools/emu/qemu/`) |
| :--- | :--- | :--- |
| Execution model | In-process C/C++ test binaries linking `librdna4_emu.a` directly | Standard QEMU PCIe device wrapper (`garnet_rdna4_qemu.c`) over `tools/emu/rdna4/` |
| PCIe topology | Direct function calls into `rdna4_emu_device_t` | Multifunction PCIe slot: Function 0 `garnet-rdna4` + Function 1 `garnet-hdau` (`1002:ab40`) |
| BAR & ROM exposure | Direct BAR0/BAR2/BAR5 C entry points | QEMU `MemoryRegion` BAR0/BAR2/BAR5, Expansion ROM BAR (`0x30`), and PCIe ReBAR resize |
| IOMMU / DMAR path | Built-in `rdna4_gmc_iommu.c` domain table | `pci_dma_rw()` per-device `AddressSpace` (`intel-iommu` in QEMU, `QemuMockIommu` in Linux CI) plus DMAR fault injection |
| Power & hotplug triggers | Direct C calls (`rdna4_emu_s3_*`, `rdna4_dcn4_hotplug`) | PCI PMCSR D3hot->D0 reset plus live QMP/HMP QOM properties (`s3-state`, `hpd-event`, `dmar-fault`, `dmar-status`) |
| Primary use | Fast invariant and display topology fuzzing in CI | Bare-metal-free `intel-iommu` / `AppleVTD` DMAR testing, OVMF BAR probing, and guest kext bring-up |

## 2. Supported SKU profiles and PCIe geometry

Pass `sku=<profile>` to `-device garnet-rdna4` (split syntax `sku=navi44|navi48|navi48-pro,bar=full|small` is also accepted; unknown or conflicting values fail closed during device realization):

| `sku` value | PCI ID | Logical VRAM | Initial BAR0 | BAR2 / BAR5 / ROM | SMU Driver IF |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `navi44-fullbar` | `1002:7590` | 16 GiB | 16 GiB (ReBAR) | 8 MiB / 1 MiB / 4 KiB | `0x31` |
| `navi44-smallbar` | `1002:7590` | 16 GiB | 256 MiB | 8 MiB / 1 MiB / 4 KiB | `0x31` |
| `navi48-fullbar` | `1002:7550` | 16 GiB | 16 GiB (ReBAR) | 8 MiB / 1 MiB / 4 KiB | `0x34` |
| `navi48-smallbar` | `1002:7550` | 16 GiB | 256 MiB | 8 MiB / 1 MiB / 4 KiB | `0x34` |
| `navi48-pro-fullbar` | `1002:7551` | 32 GiB | 32 GiB (ReBAR) | 8 MiB / 1 MiB / 4 KiB | `0x34` |
| `navi48-pro-smallbar` | `1002:7551` | 32 GiB | 256 MiB | 8 MiB / 1 MiB / 4 KiB | `0x34` |

Companion Function 1 (`-device garnet-hdau,bus=rp0,addr=00.1`) exposes `1002:ab40` with a 16 KiB Intel HDA BAR0, auto-discovers its sibling `garnet-rdna4` at Function 0 of the same slot, and fails closed if placed without a Function 0 GPU peer.

Additional `garnet-rdna4` device properties:
- `dmar-strict=on|off` (default `on`): rejects DMA when `PCI_COMMAND_MASTER` is cleared in addition to IOMMU translation checks.
- `s3-vram-loss=on|off` (default `on`): evicts sparse VRAM pages and poisons reads on D3cold or PMCSR D3hot->D0 cold resets.
- `s3-vram-poison=<uint32>` (default `0xDEADBEEF`): 32-bit pattern returned for evicted VRAM after S3 resume.
- `attach-default-sinks=on|off` (default `on`): attaches SKU-matched virtual DP and HDMI 2.1 FRL monitors with valid EDIDs at realization.

## 3. Running standalone Linux ASan+UBSan suites

No upstream QEMU source tree or macOS image is needed for offline verification:

```bash
# Mode-B QEMU PCIe device wrapper + mock intel-iommu DMAR suite
make -C tools/emu/qemu CC=clang BUILD_DIR="${TMPDIR:-/tmp}/garnet-qemu-test" test

# Mode-A virtual RDNA 4 core + multi-display stress + topology matrix suite
make -C tools/emu/rdna4 CC=clang BUILD_DIR="${TMPDIR:-/tmp}/garnet-rdna4-test" test
```

On NixOS hosts without system compilers installed, wrap both commands with `nix-shell -p clang gnumake python3 llvm --run '...'`.

## 4. `intel-iommu` DMAR fault-injection and live QMP controls

Every DMA access initiated by GMC 12.0 (`VMID 0` GART, `VMID 15` 4-level page tables), MES, VCN 5.0, or `GarnetHDAU` passes through `rdna4_gmc_iommu.c` into `garnet_rdna4_qemu.c`'s `pci_dma_rw()` bridge:

- Function 0 (`RDNA4_IOMMU_DOMAIN_GPU`) uses `garnet-rdna4`'s `PCIDevice` `AddressSpace`.
- Function 1 (`RDNA4_IOMMU_DOMAIN_HDAU`) uses `garnet-hdau`'s independent `PCIDevice` `AddressSpace`, so VT-d / `intel-iommu` enforces per-function domain separation.
- Any unmapped IOVA, post-unmap use-after-free, read/write permission mismatch, cross-domain access, disabled `PCI_COMMAND_MASTER`, or D3 power-state DMA attempt fails closed (read buffers are filled with `0xFF`, traps are logged in `rdna4_emu_device_t.traps`, and fault details are captured in `dmar-status`).

While a patched QEMU VM is running with `-qmp unix:/tmp/garnet-qemu-qmp.sock,server=on,wait=off`, drive fault injection, hotplug, and S3 transitions using standard QMP `qom-set` and `qom-get` calls:

```json
{"execute": "qmp_capabilities"}

{"execute": "qom-set", "arguments": {
  "path": "/machine/peripheral/gpu0",
  "property": "dmar-fault",
  "value": "domain=0,iova=0x100000000,size=0x1000,dir=rw,count=1,kind=uaf"
}}

{"execute": "qom-get", "arguments": {
  "path": "/machine/peripheral/gpu0",
  "property": "dmar-status"
}}

{"execute": "qom-set", "arguments": {
  "path": "/machine/peripheral/gpu0",
  "property": "hpd-event",
  "value": "port=0,connected=0"
}}

{"execute": "qom-set", "arguments": {
  "path": "/machine/peripheral/gpu0",
  "property": "hpd-event",
  "value": "port=0,connected=1,short=1"
}}

{"execute": "qom-set", "arguments": {
  "path": "/machine/peripheral/gpu0",
  "property": "s3-state",
  "value": "d3cold"
}}

{"execute": "qom-set", "arguments": {
  "path": "/machine/peripheral/gpu0",
  "property": "s3-state",
  "value": "d0"
}}
```

Supported `dmar-fault` values:
- `off` / `clear`: disable active fault injection.
- `next`: fail the next DMA read or write on any domain once.
- `domain=<0|1|any>,iova=0x<addr>,size=0x<len>,dir=<r|w|rw>,count=<N>,kind=<unmapped|uaf|perm|cross-domain>`: match a domain, address range (`size=0` matches all addresses), and direction (`count=0` stays armed until cleared).

## 5. Staging into an upstream QEMU tree and launching OVMF (`UNTESTED` end-to-end)

Because Garnet does not vendor upstream QEMU source, stage the device out-of-tree with `integrate-qemu.sh` (which also stages `src/dcn41/dcn41_hdmi_frl.{h,c}` required by `rdna4_dcn4.c`):

```bash
# Preview staging plan and Meson/Kconfig snippets without modifying QEMU_SRC
bash tools/emu/qemu/integrate-qemu.sh --qemu-src /path/to/qemu --dry-run

# Stage files and append guarded blocks to hw/display/meson.build and Kconfig
bash tools/emu/qemu/integrate-qemu.sh --qemu-src /path/to/qemu --apply-meson
```

`integrate-qemu.sh` inspects `<qemu-src>/VERSION` and reports compatibility flags (`-DGARNET_QEMU_PRE_91`, `-DGARNET_QEMU_PRE_92`, `-DGARNET_QEMU_PRE_10`) when building against older QEMU releases. Pass `--uninstall` to cleanly revert the staging directory and guarded blocks.

Use `launch-ovmf-smoke.sh` to print or launch a `q35` + `intel-iommu` + OVMF/OpenCore VM:

```bash
# Print the full QEMU command and QMP examples on Linux without a disk image
bash tools/emu/qemu/launch-ovmf-smoke.sh --sku navi48-fullbar --dry-run

# Launch once a patched QEMU binary, OVMF firmware, and OpenCore image are available
GARNET_QEMU_BIN=/path/to/qemu-build/qemu-system-x86_64 \
GARNET_OVMF_CODE=/path/to/OVMF_CODE.fd \
GARNET_OVMF_VARS=/path/to/OVMF_VARS.fd \
GARNET_OPENCORE_IMG=/path/to/OpenCore.img \
bash tools/emu/qemu/launch-ovmf-smoke.sh --sku navi44-smallbar
```

The live QEMU binary build and guest macOS `AppleVTD` boot remain **`UNTESTED`** until run against a compiled upstream QEMU checkout with OVMF and OpenCore images. See [docs/rdna4/applevtd-iommu.md](applevtd-iommu.md) for bare-metal `AppleVTD` acceptance criteria.
