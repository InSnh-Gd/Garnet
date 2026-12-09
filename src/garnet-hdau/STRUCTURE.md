# `src/garnet-hdau` structure

`GarnetHDAU.kext` (`org.garnet.hdau`) is the standalone macOS x86_64 IOKit kernel extension for the RDNA 4 PCIe HD Audio display-audio function (`1002:ab40`, companion function `.1` of Navi 44 and Navi 48 GPUs). It links only against `IOPCIFamily` and standard `com.apple.kpi.*` KPIs, sharing ABI headers and PCI/ASIC helpers from `../garnet/src` via `-I../garnet/src`.

## Files by responsibility

| File | Responsibility |
| --- | --- |
| `Info.plist` | `org.garnet.hdau` bundle metadata, default-category `GarnetHDAU` personality (`IOPCIMatch=0xAB401002`, `IOProbeScore=10000`, no `IOMatchCategory`), and minimal KPI imports |
| `Makefile` | AuxKC (`all`), BootKC (`bootkc` / `GARNET_BOOTKC_LATEBIND=1`), and host test (`test`) targets; compiles `../garnet/src/amd/amdgpu_asic.cpp` and `../garnet/src/amd/garnet_pci_util.cpp` directly |
| `src/kmod_info.c` | `org.garnet.hdau` kmod entry/exit symbols synced with `../garnet/src/garnet_version.h` |
| `src/GarnetHDAU.{h,cpp}` | `GarnetHDAU` `IOService`: registry-only `.0` sibling probe gate, deferred MMIO bring-up bound to same-slot `GarnetDriver` publication, power-interest ordering, CORB/RIRB and cyclic 192 KiB PCM DMA ring, and framebuffer audio-rate replay |
| `src/GarnetHDAUUserClient.{h,cpp}` | Single-client `GarnetHDAUUserClient` external-method dispatch and shared PCM/control memory mapping for `GarnetDisplayAudio.driver` |
| `src/hdau_gate_pure.h` | Pure-logic static probe gate, 30 s GPU-bind decision state, and display-audio rate replay cache |
| `src/hda_controller_pure.h` | Pure-logic HD Audio 1.0a controller, CORB/RIRB command ring, AMD display codec topology discovery, BDL builder, and stream descriptor programming |
| `tests/Makefile` | Host ASan+UBSan regression runner |
| `tests/hda_controller_test.cpp` | Controller reset, CORB/RIRB, codec routing, BDL, and S5 link shutdown tests |
| `tests/hdau_gate_test.cpp` | Probe gate, RDNA 4 sibling PCI table coverage, GPU-bind wait/bind/timeout and watchdog-arm regressions, and rate replay cache tests |

## Shared headers (single source in `../garnet/src`)

- `../garnet/src/dcn/GarnetHDAUABI.h` (user-client ABI shared with `src/garnet-display-audio`)
- `../garnet/src/dcn/GarnetAudioRate.h` (kernel message contract shared with `AMDGarnetPrimaryFramebuffer`)
- `../garnet/src/amd/amdgpu_asic.{h,cpp}` (Navi 44 / Navi 48 PCI ID table)
- `../garnet/src/amd/garnet_pci_util.{hpp,cpp}` (PCIe MMIO liveness and S5 quiesce helpers)

## Building and testing

```sh
make -C src/garnet-hdau test
make -C src/garnet-hdau all MKSDK=/path/to/MacKernelSDK
make -C src/garnet-hdau bootkc MKSDK=/path/to/MacKernelSDK
```
