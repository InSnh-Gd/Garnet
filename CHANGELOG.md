# Changelog

All notable user-visible changes to Garnet are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and Garnet adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html) with separate `stable` (`main`) and `cutting-edge` release channels.

## [Unreleased]

## [0.2.8b2] - 2026-12-18

Pre-release `0.2.8b2` for RDNA 4 GPUs on macOS 26. This beta builds on `0.2.8b1` with kernel DMA/IOSurface and Metal standin-texture fixes for Issue #21.

### Fixes
- Fixed `<4 GiB` DMA and host-import rejections on systems with `TOLUD > 2.5 GiB` (`ramtop_pure.h` / `garnet_dma_mapper.cpp`): DMA validation now trusts UEFI `EfiConventionalMemory` ranges below 4 GiB and hard-refuses only fixed platform MMIO `[0xFEC00000..0x100000000)`, `EfiMemoryMappedIO` overlaps, and dynamic PCI BAR ranges, with rate-limited refusal logs across DMA mapping and `IOAccelResource2` / host-import paths. (83964c44)
- Fixed single-plane `IOSurface` shared-VRAM imports with trailing page padding being misclassified as multi-plane surfaces (`garnet_ioaccel_res_pure.h` / `garnet_ioaccel_res.cpp`). (83964c44)
- Fixed standin `IOSurface` `bytesNoCopy` lock ordering and GFX12 DCC parity in `GarnetMetal`: plane offsets are now computed strictly from locked `IOSurfaceLock` base addresses before reading `pbase`, and `MTLTextureUsagePixelFormatView` textures chain `VkImageFormatListCreateInfo` so RADV keeps Inline DCC enabled. (870e9029)
- Fixed standin `IOSurface` readback stalls and redundant copies in `GarnetMetal`: standin writeback staging now uses `GM_SHARED_VRAM_GTT_ONLY` (preventing silent write-combined BAR0 VRAM spill, with a `MOVNTDQA` streaming-load fallback for emergency WC reads), superseded async writebacks coalesce before publish, `MTLStoreActionDontCare` attachments skip unnecessary writeback tracking, and read-only `Managed` `NoCopy` buffers can spill to Full-BAR VRAM on GTT OOM while staying cached GTT first. (870e9029)

## [0.2.8b1] - 2026-12-18

Pre-release `0.2.8b1` for RDNA 4 GPUs on macOS 26. This beta builds on `0.2.7` with configurable HDR10 SDR reference white and locked-HDR brightness slider bridging, plus fixes for Safari/`WebKit.GPU` sandboxing, multi-process GTT exhaustion, and an early BootKC kernel panic on macOS 26.7.3.

### New features
- Configurable HDR10 SDR reference white (`80` to `1000` nits; `0`/unset keeps the default `203` nits hardware bypass) across primary, secondary, and 2:1 ODM pipes using a PQ-domain soft-shoulder LUT in `MPCC_OGAM` so SDR desktop content is no longer stuck dim on external HDR10 monitors. Configure live per display or via boot arguments (`garnet-hdr-refwhite=<80..1000>`) in `Garnet.app` Display Options or `garnetctl display-options --hdr-refwhite`. (18460f35, a3322de3, a1447c37)
- Locked-HDR macOS brightness slider bridging: on HDR10 monitors whose OSD and DDC/CI brightness lock in HDR mode, moving the macOS brightness slider adjusts HDR10 SDR reference white live (`80` to `min(peak, 600)` nits) while keeping physical SDR DDC brightness isolated across HDR10 switches (`garnet-hdr-slider=0` disables, `1`/unset = auto on locked HDR monitors, `2` = force in HDR10 via `Garnet.app` or `garnetctl display-options --hdr-slider off|auto|force`). (18460f35, a3322de3)

### Fixes
- Fixed `com.apple.WebKit.GPU` (Safari) being misclassified as Small-BAR with stale `128 MiB`/`256 MiB` memory caps when macOS 26 Seatbelt denies IORegistry `iokit-get-properties` reads. Sandboxed Metal clients now derive Full-BAR policy and memory caps from Seatbelt-free Vulkan device properties (`>= 90%` visible VRAM threshold) without triggering `deny(1)` traps. (f0bceec0)
- Fixed multi-process GTT exhaustion and `WebKit.GPU` / `WindowServer` crashes (`GlyphCache` `SIGSEGV`, `create_pipeline_state` `SIGABRT`, nil client-storage textures, and `0x0` UTCL2 faults): raised the global GTT cap ceiling from `4 GiB` to `8 GiB` with a `256 MiB` reserve for writable host-memory imports, capped per-process non-VRAM GTT recycling at `128 MiB`, added synchronous staging/ring eviction and transient Full-BAR BAR0 spill (never retained in `free_list` after completion) on GTT OOM, made inline argument/bytes OOM fail closed, and added monotonic timeline-value caching to skip redundant `TIMELINE_QUERY` userclient calls. (f0bceec0)
- Fixed an early (~0.75 s) BootKC kernel panic (`Taking non-sleepable RW lock with preemption enabled`) on macOS 26.7.3 caused by calling `vnode_open()` before `bsd_init()` mounts the root filesystem; all BootKC VFS paths now gate on `IOBSD` + `vfs_rootvnode()` and defer cleanly until root VFS is mounted. (f0bceec0)

## [0.2.7] - 2026-12-18

Stable `0.2.7` release for RDNA 4 GPUs on macOS 26. This release builds on `0.2.7b1` and `0.2.7b2` (including every user-visible change since `0.2.5`), turns runtime GFXOFF on by default, and adds boot handoff, display, Metal, video, and sensor fixes.

### Upgrade notes
- BootKC users upgrading from `0.2.5`, a `0.2.6` beta, `0.2.7b1`, or `0.2.7b2` must update OpenCore EFI before rebooting. This release needs matching `0.2.7` kexts in `EFI/OC/Kexts/`. `Garnet.app` reminds you after installation and offers a one-click OpenCore EFI update. If you reboot with an older kext anyway, Garnet falls back to software graphics instead of a black screen with only a cursor.
- Full SIP users need to unlock filesystem protection in `Garnet.app` (or run `garnetctl sip unlock-fs`), reboot, install the update and update OpenCore EFI, then reboot again. You can re-lock Full SIP afterward.
- Disable Garnet (`garnet=0`) or uninstall it before installing a macOS update. If you use Full-BAR, switch back to Small-BAR first (or use `GarnetRecover.efi` option `[4]` if a macOS update breaks Full-BAR booting).

### Changes since 0.2.7b2
- Runtime GPU idle power gating (GFXOFF) is now on by default, with 1,000 ms idle hysteresis and sleep/wake safeguards. If your system hits wake issues, turn off Idle GPU Sleep in `Garnet.app` or add `garnet-gfxoff=0` to boot arguments. (6e8be13f)
- Display clocks (`DISPCLK` and `DPPCLK`) now track per-pipe minimum floors and step down safely when display demand drops (`garnet-dispclk-lower=0` disables lowering). Dual-display DPMS also unpins memory clocks (`UCLK`) once the secondary display finishes blanking. (cfa6652d, 398d926d)
- Boot handoff to the desktop now publishes `AAPL,boot-display`, clears the console framebuffer with a write barrier, and coalesces WindowServer display updates during transitions (`WSAA Defer`). This keeps the Apple boot logo, progress bar colors, and cursor handoff clean without duplicate DisplayPort HDR10 syncs or multi-second blanking on same-timing SDR/HDR10 switches, and adds bounded lease retries plus a lock-free transition watchdog so secondary displays come up cleanly. (56cf4022, d7cde941, b07e2d0a, 522ec2b6, afcb9f8f)
- DisplayPipe tiled scanout (`SW_64KB_2D`) now applies matching 4-BPP (SDR/10-bit) and 8-BPP (FP16 HDR10) DML 2.1 snapshots on depth flips. This release also fixes washed-out HDR10 (`RGhA`) output from double-PQ encoding and sends an explicit SDR (`EOTF=0`) InfoFrame on DisplayPort when exiting HDR10. (00355bf9, 55c0edb7)
- Fixed DCN 4.01 color-management and output-format edge cases across displays: odd horizontal timings (`OTG_H_TIMING_DIV_MODE_MANUAL`), 6-bpc links, DVI-TMDS detection, HDMI YCbCr 4:2:0 random dithering and unplug state resets, 2:1 ODM partner-pipe rollback, color-matrix register setup, and deferred SDR gamma/CLUT updates during HDR10 and display switches. (48d078ca, 305d5b7e, c0d14efa, b07e2d0a)
- Rotating a primary display 90, 180, or 270 degrees no longer hides the pointer (macOS falls back to its rotated software cursor cleanly across sleep and wake), and the display mode table cap increased from 512 to 1,024 so high-refresh HiDPI, HDR, and rotated mode lists are not truncated. (7ed2b30f)
- Periodic software VBL fallback now schedules against absolute Mach deadlines to avoid timing drift, and multi-VMID MES TLB invalidation combines flushes into one hardware request. (a5b91e34, 836fcce3)
- Metal updates: implemented `-[MTLTexture newTextureViewWithDescriptor:]`, fixed `Depth32Float_Stencil8` and `X32_Stencil8` copy byte sizing with 4-byte-aligned temporary scratch copies for unaligned depth/stencil uploads and readbacks, and closed a `waitUntilScheduled` synchronization edge case on non-`ioaccel_vram` (`host_import` and Small-BAR) IOSurface writes. (6d3c20ba, 6a4001cf, 7124b863)
- Hardware video fixes: added H.264 dynamic IDR resolution resize and in-band SPS/PPS updates in VideoToolbox (`libgarnetvt.dylib`), and added AppleGVA HEVC Main Still Picture, SPS/PPS scaling lists, and SPS long-term reference picture support so macOS 26 HEIC wallpapers and still images decode without black thumbnails. (22b80fac, 6588cef9, 9ca838a6)
- `SMCGarnetGPU.kext` now exposes lowercase per-GPU temperature aliases (`TG{i}d`, `TG{i}p`) alongside uppercase `TG{i}D`/`TG{i}P` and maps `TG1d` to GPU 0 VRAM temperature on single-GPU setups for iStat Menus compatibility. (8b20f294)
- Updated `README.md`, `README.zh-CN.md`, and architecture docs to cover default-on GFX12 Inline DCC VRAM compression (`garnet-dcc=0`, `garnet-dcc-scanout=0`) and clarify that macOS `AppleVTD` drives Intel VT-d (`DMAR`) only (AMD hosts run verified physical passthrough over the 1 GiB `VMID 0` GART, while bare-metal Intel VT-d remains untested). (fcacb263, 5f8a2d0d)

### Highlights in 0.2.7 (since 0.2.5)
- ACPI S3 deep sleep and wake are on by default (`garnet-s3=0` or `Garnet.app` disables them), with SDMA7 VRAM save/restore and post-D3cold display recovery.
- DisplayPort 2.0/2.1 (UHBR), default-on HDMI 2.1 (FRL with DSC), passive DisplayPort-to-HDMI (DP++) adapters, and HDMI TMDS YCbCr 4:2:0 output with automatic link-rate or TMDS fallback, supporting up to 4K at 160 Hz with HDR10.
- Zero-copy tiled VRAM display pipeline (`GarnetDisplayPipe`) with default-on GFX12 Inline DCC VRAM compression, hardware cursors on primary and secondary displays, System Settings and `garnetctl display-rotate` rotation, FreeSync VRR (standby until enabled in System Settings), DDC/CI brightness on primary and secondary displays, and standalone `GarnetHDAU.kext` display audio.
- 5-point custom fan curve, Zero-RPM temperature and hysteresis, GPU power limit (PPT) offset (including `-30%` minimum on macOS 26), Activity Monitor GPU usage stats, and optional `SMCGarnetGPU.kext` VirtualSMC telemetry (Stats, iStat Menus) that leaves fan keys to `SMCSuperIO` when present.
- Apple MLX FP16 and BF16 matrix math on RDNA 4 matrix units (about 7x to 10x faster than scalar shaders, up to about 38 TFLOP/s on an RX 9060 XT 16 GB, reporting `amdgpu_gfx12`), Full-BAR immediate Metal buffer placement in VRAM, and updated bundled Mesa RADV and `metal2vulkan` builds.
- Unified Vulkan Video hardware decode/encode backend across VideoToolbox, AppleGVA, and MediaExtension with direct GPU frame writeback, fixes for H.264/HEVC VBR, dynamic resolution changes, alpha-channel video, and AV1 film grain, and non-interference with Wine/CrossOver.
- Expanded 1 GiB `VMID 0` GART and persistent `IODMACommand::kMapped` DMA mappings (physical passthrough verified on AMD AM5; bare-metal Intel VT-d compatibility untested).
- Radeon RX 9070 (16 GB), RX 9070 GRE (12 GB), and RX 9060 XT (8 GB) are now supported instead of experimental alongside RX 9060 XT (16 GB) and RX 9070 XT (16 GB).
- Redesigned `Garnet.app` with plain-language tabs and post-install guidance, BootKC kext-mismatch fallback to software graphics, `GarnetRecover.efi` option `[4]` Small-BAR boot fallback, quarantine-free installs, and privacy-scrubbed diagnostics export capped at 200 MiB.

### Known issues
- Runtime power management (`garnet-runpm=1`) stays off by default. Runtime GFXOFF (`garnet-gfxoff=0` disables) and ACPI S3 deep sleep (`garnet-s3=0` disables) are on by default.
- Systems with an unclaimed integrated GPU enabled in BIOS can wait about 90 seconds before entering sleep. Disable the unused iGPU in BIOS or load a driver for it to avoid the delay.
- Hardware IOMMU (`AppleVTD`): macOS drives Intel VT-d (`DMAR`) only and has no native AMD-Vi (`IVRS`) driver. AMD hosts run verified physical passthrough over the 1 GiB `VMID 0` GART (`Garnet,IommuStatus = "off-no-iommu"`); bare-metal Intel VT-d (`DisableIoMapper = false`) has not been tested on real hardware yet.
- Passive DisplayPort-to-HDMI (DP++) adapters and HDMI TMDS YCbCr 4:2:0 modes have not been verified on physical displays yet.
- Radeon RX 9060 and Radeon AI PRO R9700 / R9700S are still experimental and untested on real hardware. Radeon AI PRO R9600D is still blocked.

## [0.2.7b2] - 2026-12-17

### Changed
- Enabled ACPI S3 deep sleep and wake by default (`garnet-s3=0` kill-switch) with faster VRAM save/restore and post-D3cold display recovery. (d79750a9, 056b67cc, ea61f90a, a9a8888b, 15bf3944, af37b363)
- Added passive DisplayPort-to-HDMI (DP++) and HDMI YCbCr 4:2:0 support, exposed display rotation in macOS System Settings and `garnetctl display-rotate`, and graduated Radeon RX 9070 (16 GB) out of experimental. (8620cdde, a4b57752, 86f5dcb5, d9fe9e6f, 02c43254)
- Fixed dual-monitor 4K 160 Hz HDMI 2.1 drag stutter and glitches, rapid primary DisplayPort rotation failures, desktop sync-timeout freezes, Finder/Dock unplug deadlocks, and concurrent graphics resource teardown panics; upgraded diagnostics export with tail-retained logs, crash/hang digests, sleep/power context, and a 200 MiB archive cap. (cbe90daa, 087d40d0, be3cfbfd, c3a348de, 8c2841da, 189c00d7)

## [0.2.7b1] - 2026-12-17

This section covers every user-visible change since `0.2.5`. The `0.2.6` betas were never published as a stable release, so their changes are included here.

### Upgrade notes
- BootKC users upgrading from `0.2.5` or a `0.2.6` beta must update OpenCore EFI before rebooting. This release needs matching `0.2.7b1` kexts in `EFI/OC/Kexts/`. `Garnet.app` reminds you after installation and offers a one-click OpenCore EFI update.
- Full SIP users need to unlock filesystem protection in `Garnet.app` (or run `garnetctl sip unlock-fs`), reboot, install the update and update OpenCore EFI, then reboot again. You can re-lock Full SIP afterward.
- Disable Garnet (`garnet=0`) or uninstall it before installing a macOS update. If you use Full-BAR, switch back to Small-BAR first (or use `GarnetRecover.efi` option `[4]` if a macOS update breaks Full-BAR booting).

### Added
- DisplayPort 2.0/2.1 (UHBR) and HDMI 2.1 (FRL with DSC) output, which enables high refresh 4K modes such as 4K at 160 Hz with HDR10. Garnet drops to a lower link rate automatically when a cable or display cannot hold full speed. (a60d7495, 93f3df08, 13bb0b09, 45e85da2, e7e76782)
- Secondary displays now get a hardware cursor, which fixes choppy pointer movement and high WindowServer CPU use. They also support DDC/CI brightness, DisplayPort and HDMI audio, HDR10, variable refresh rate, and rotation. (a1b23916, b09cc46b, 47e7ec0e, 57847061)
- Display rotation (90, 180, and 270 degrees) and macOS variable refresh rate (FreeSync) on primary and secondary displays. VRR stays in standby until you turn it on in macOS, so idle power stays low. (728bc54c, 57847061)
- Fan and power controls in `Garnet.app` and `garnetctl`: a 5-point custom fan curve, Zero-RPM temperature and hysteresis settings, and a GPU power limit offset. (992471c9, c53509f7)
- `SMCGarnetGPU.kext` reports GPU temperatures, board and rail power, core voltage, and fan speeds through VirtualSMC, so monitoring apps such as Stats and iStat Menus can show them. When `SMCSuperIO` or another fan plugin is installed, it leaves fan readings to that plugin to avoid a boot panic. OpenCore Assistant installs and enables it when `Lilu.kext` and `VirtualSMC.kext` 1.3.8 or newer are present. (e0f11f2e, 358a8abb, 269daccd)
- Apple MLX FP16 and BF16 matrix math now runs on the RDNA 4 matrix units under Metal 3. In our tests this was about 7x to 10x faster than scalar shaders, reaching about 38 TFLOP/s on an RX 9060 XT 16 GB. MLX now reports the GPU architecture as `amdgpu_gfx12` instead of `Unknown`. (6efd17ae, a20bf540)
- Exported diagnostics from `Garnet.app` have usernames, hostnames, hardware IDs, and private IP addresses removed automatically. (ef128fbf, b8d9eafd)
- `GarnetRecover.efi` has a new option `[4]` that switches OpenCore to Small-BAR from the boot menu, for when a macOS update breaks Full-BAR patching. (fe143052)
- Persistent `IODMACommand::kMapped` DMA mappings and an expanded 1 GiB `VMID 0` GART (`32 x 16 MiB` paging slots, lazy TLB invalidation, 256-entry LRU mapping cache, hang quarantine, and S3 teardown) for AppleVTD (Intel VT-d) compatibility. Because macOS has no native AMD-Vi (`IVRS`) driver, AMD AM5 testing verified the physical-passthrough + 1 GiB GART path (`Garnet,IommuStatus = "off-no-iommu"`); bare-metal Intel VT-d (`DisableIoMapper = false`) has not been tested yet. (7c5765e6, d0b857c8, dd4be832)
- GPU usage statistics are now reported to Activity Monitor. (3ced94ac)
- Radeon RX 9070 GRE and RX 9060 XT 8 GB are now supported instead of experimental. (ff1ee26b)

### Changed
- `Garnet.app` has a simpler layout with plain-language guidance on the Install, OpenCore, Status, App Tuning, Vulkan, and MetalFX tabs, and prompts you with next steps after installation. (7a4c818e)
- The desktop now uses a single zero-copy display pipeline that can show tiled and compressed VRAM directly on one or two monitors. (64e93c02, 6019ec65, 85ba5ae7, f38de368, 2472e3ae)
- HDMI 2.1 FRL output is on by default (it was off in `0.2.5`). If negotiation fails, Garnet falls back to a lower rate or to TMDS. (13bb0b09, 269daccd)
- DisplayPort and HDMI audio moved into its own kext, `GarnetHDAU.kext`. (1064f6f1)
- Hardware video decoding for VideoToolbox, AppleGVA, and MediaExtension now uses one Vulkan Video backend, and the GPU writes decoded frames back without CPU copies. (1b8c4209, a11f355a)
- On Full-BAR systems, managed Metal buffers move to VRAM right away for faster compute. Small-BAR systems still move them on demand. (baf78041)
- Runtime GPU power saving received stability fixes. It is still off by default and can be turned on in `Garnet.app`. Display power saving stays on by default; an RX 9060 XT idled at about 26 to 29 W in testing. (6e3082d5, d2e7e75c)
- OpenCore Assistant removes retired pre-Garnet kexts from `EFI/OC/Kexts/` and from recovery backups, and drops obsolete boot arguments. Switching between AuxKC and BootKC removes leftover Garnet kexts and leaves third-party kexts alone. (269daccd, fe143052)
- Updated the bundled Mesa RADV and `metal2vulkan` builds. (65cbcf08, dbefa598, 6efd17ae)

### Fixed
- Upgrading a BootKC install without updating OpenCore EFI first no longer boots to a black screen with only a cursor. If an older kext is still loaded, Garnet falls back to software graphics so the desktop stays visible. (9ab2db1b, 7a4c818e)
- HDR10 on DisplayPort no longer looks overexposed or clips brightness at unscaled resolutions such as 1080p, 1440p, and native 4K. Washed-out HDR10 colors are fixed, and new dithering removes visible banding in 10-bit gradients. (ad68081e, 2a49f7f4)
- HDMI monitors keep their own color profile instead of falling back to Rec. 2020. (a1b23916)
- Fixed black screens on cold boot, hangs when plugging in a display, and freezes or flicker during mode switches and brightness changes. (7177a5ac, 7f661cb7, ad68081e)
- The brightness slider stays in sync with DDC monitors, secondary display audio keeps working after a mode change, and HDR10 no longer stays active after you unplug an HDR display. (27250660, 4b6ce268, ad68081e)
- Fixed a hang during early boot when `SMCGarnetGPU.kext` loaded alongside Lilu and other VirtualSMC plugins. (6a78efe5)
- The boot watchdog no longer misreads slow boots from slower drives or FileVault volumes as failures. Machines with emulated NVRAM get a disk-based watchdog fallback. (a43b4e83, 9437af0a, 278747f7)
- Fixed a kernel panic during display mode switches. (824cca66)
- Fixed memory allocation errors (`0xe00002be`) on GPUs with more than 4 GiB of VRAM and in AuxKC installs. (1da3af80, b10f3daf)
- Fixed corruption while live-resizing windows and visual artifacts from reused graphics memory. (47d6c187, 5e468522)
- Fixed Metal and OpenGL rendering and stability bugs, including missing screen clears, corrupted frames in apps that draw into an image they also read, stalls while compiling shaders for some compute workloads, shader cache permission errors in sandboxed apps such as Safari, and broken desktop widget rendering. (077efa8b, e72d1db7, 1e656ff9, 5ea76122, b9fafc8d)
- Fixed hardware video export problems in video editors with H.264 and HEVC variable bitrate, HEVC streams that change resolution partway through, video with an alpha channel, and AV1 film grain. (3f3c10b9, 98e85cd3)
- Garnet's video acceleration no longer interferes with Wine and CrossOver apps. (7c31d78a)
- `Garnet.app` now shows negative GPU power limit minimums correctly on macOS 26 instead of `0%`. (269daccd)
- Kexts (including BootKC builds), bundles, tools, and `GarnetRecover.efi` install without macOS quarantine flags. (05b46a9a, 269daccd, 841a9a3d)

### Known issues
- HDMI 2.1 at 4K 160 Hz can still stutter or tear while you drag windows, and switching into 4K 160 Hz at runtime can briefly glitch the display. Setups with two monitors are affected most, and DisplayPort handles this mode better. Fixes are planned for `0.2.7b2`.
- Rotating the primary DisplayPort monitor through several angles in quick succession can fail a mode switch and require a reboot. Rotating a secondary display works.
- Runtime GPU power saving and ACPI S3 deep sleep are off by default. macOS idle sleep prevention stays on by default.
- Passive DisplayPort-to-HDMI (DP++) adapters and HDMI YCbCr 4:2:0 modes are not supported yet. Both are planned for `0.2.7b2`.
- Radeon RX 9060, RX 9070, and Radeon AI PRO R9700 / R9700S are still experimental and have not been tested on real hardware. Radeon AI PRO R9600D is still blocked.

## [0.2.5] - Pending hardware sign-off

### Changed
- Consolidated pre-`v0.2.6` stability, boot watchdog, display pipe hook, MES/VMID/GFXOFF hardening, and Metal timeline sync fixes on `main`.

## [0.2.0] - 2026-11-30

### Added
- Standalone `Garnet.kext`, `GarnetAccel.kext` (direct-PCI `GarnetAccelerator` with `GarnetMetalOps` ABI 4+ and pure-IOKit boot sequencing), `GarnetPCIBarCompat.kext`, and `GarnetRecover.efi`.
- Default-ON zero-boot-arg desktop configuration, default-allow app policy with `app-denylist.txt`, and `garnetctl verify`.
- Metal 3 and Metal 4 acceleration via Rust `libgarnetxlate.dylib`, GFX12 WMMA `matmul2d`, multi-level ray tracing with motion blur, Raster Order Groups, and persistent shader/pipeline caching.
- Built-in AMD FidelityFX FSR 3.1.4/3.1.6 MetalFX backend and external FSR 4 provider interface.
- OpenGL 4.1 acceleration, calibrated `RLC_REFCLK` GPU timestamps, VCN 5.0 hardware video decode/encode (`libgarnetvt.dylib`, `GarnetVideoDecoder.appex`, optional `GarnetVADriver.bundle`).
- 10-bit SDR, 10/12-bit DSC, gated DisplayPort HDR10, experimental DP + HDMI dual display, idle-sleep safeguard, opt-in ACPI S3, and compact LZMA (`ULMO`) `.dmg` packaging with LGPL-3.0 Section 4 notices.

---

For detailed `v0.2.0` and earlier (`v0.1.2`, `v0.1.1`, pre-Garnet) historical release notes, see [CHANGES.md](CHANGES.md).
