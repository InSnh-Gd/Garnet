# Garnet display audio HAL plug-in (`GarnetDisplayAudio.driver`)

`GarnetDisplayAudio.driver` is a userspace macOS CoreAudio `AudioServerPlugIn` installed under `/Library/Audio/Plug-Ins/HAL/`. It pairs DDC/CI monitor amplifier volume (`VCP 0x62` Speaker Volume) and mute (`VCP 0x8D` Audio Mute) controls with the in-kernel `GarnetHDAU` PCIe HD Audio controller (`1002:ab40`, shared across RDNA 4 Navi 44 and Navi 48 GPUs) so macOS System Settings, Control Center, and F10-F12 volume keys drive external DisplayPort and HDMI monitor audio directly without Accessibility permissions or Sealed System Volume changes.

`GarnetHDAU` owns the HD Audio register block, CORB/RIRB codec transport, codec pin/converter routing, and a cyclic 192 KiB PCM DMA buffer. The HAL plug-in opens `GarnetHDAUUserClient`, maps the shared PCM buffer and read-only seqlock control page, converts CoreAudio `Float32` frames to 16-bit LPCM in `DoIOOperation(WriteMix)`, and anchors `GetZeroTimeStamp` to hardware `SDxLPIB` ring wraps. DisplayPort audio playback and DDC volume control are live-verified on RX 9060 XT in Full SIP (`0x00000000`) BootKC mode as well as AuxKC mode.

## Fail-closed discovery and opt-out

Audio devices are created only for external displays that have both an open `GarnetHDAU` user-client mapping and an active or ready DCN `Garnet,AudioState` on the ancestor framebuffer. When `IODisplayParameters` exposes `speaker-volume` (`max > min`), those DDC ranges are used directly. In Full SIP BootKC mode (or when `IODisplayParameters` omits `speaker-volume`), active `GarnetHDAU` endpoints are still exposed and probe `VCP 0x62` and `VCP 0x8D` over `IOI2CInterface` whenever DDC is enabled. Displays reporting `Garnet,AudioState` as `off`, `unsupported`, `inactive`, or `error` are excluded.

Hotplug notifications (`kIOMatchedNotification` and `kIOTerminatedNotification` on `AppleDisplay` and `GarnetHDAU`) reconcile the device list on a serial dispatch queue and notify `coreaudiod` via `kAudioPlugInPropertyDeviceList`.

Audio is enabled by default (`garnet-audio=1`, `GARNET_DISPLAY_AUDIO=1`) and fails closed to zero devices when disabled through any of these controls:

- Kernel boot argument `garnet-audio=0` (marks `Garnet,AudioState` inactive; `garnet-ddc=0` and `garnet-i2c=0` disable DDC monitor volume and mute I/O only and do not block PCM audio playback).
- Environment variable `GARNET_DISPLAY_AUDIO=0` (accepts `0`, `false`, `off`, or `no`).
- Preference domain: `defaults write org.garnet.display-audio Disabled -bool true`.

## Volume, mute, and coalescing contract

CoreAudio volume and mute controls map onto monitor hardware state in `garnet_display_audio_core.{h,c}`:

- CoreAudio `Float32` scalar `[0.0, 1.0]` maps linearly to `[-60.0 dB, 0.0 dB]` and rounds to the display's reported VCP `0x62` integer range `[vcp_min, vcp_max]` (such as `0..100`, `0..63`, or `0..255`). Every integer VCP step round-trips cleanly.
- When the display advertises `audio-mute-and-screen-blank`, muting writes `VCP 0x8D = 0x01` and unmuting writes `VCP 0x8D = 0x02`, writing `0x62` first if volume changed while muted so monitors do not pop at the previous level. When `VCP 0x8D` is absent, muting writes `VCP 0x62 = 0` while preserving `restore_vcp`, and unmuting restores `VCP 0x62 = restore_vcp`.
- Raising volume while muted unmutes and updates the CoreAudio mute control. Dragging volume to `0.0` writes `VCP 0x62 = 0` without erasing `restore_vcp`; muting and unmuting from `0.0` restores the last audible level, while calling unmute when already unmuted leaves `0.0` unchanged.
- `SetPropertyData` updates cached state immediately and arms a background timer (`16 ms` burst coalesce window, `50 ms` minimum settle interval per VESA DDC/CI 1.1). Rapid F11/F12 key repeats and slider drags collapse to the latest target value without building a command queue. Three consecutive I2C/IOKit failures trip exponential backoff (`5 s` up to `120 s`), resetting on the next successful write or display replug.

## Kernel HDA PCM architecture

### Driver host execution under Full SIP

`com.apple.audio.coreaudiod.sb` restricts the `coreaudiod` daemon itself to native `IOAudioFamily` user clients. Because `GarnetDisplayAudio.driver` omits `AudioServerPlugIn_SandboxSafe`, macOS hosts the plug-in out-of-process inside `com.apple.audio.Core-Audio-Driver-Service.xpc`, which runs unsandboxed as `_coreaudiod` (uid 202) with `com.apple.private.audio.driver-host`. `GarnetHDAU::newUserClient` admits only administrator tasks or uid 202 callers holding `com.apple.private.audio.driver-host`, allowing the driver host to open `GarnetHDAUUserClient` and map shared memory under Full SIP while blocking unprivileged processes.

### Kernel `GarnetHDAU`

`GarnetHDAU` is an `IOPCIDevice` personality in `Garnet.kext` (`IOPCIMatch = 0xAB401002`), included in both the Full SIP `--mode bootkc` late-bind `Info.plist` and the AuxKC `Info.plist`. It joins the PCI power-management tree (`fPci->joinPMtree(this)`) for S3 sleep readiness and initializes the audio path in six steps:

1. Enables PCI memory space and bus mastering, clears PCIe `NoSnoopEn`, maps 16 KiB BAR0, verifies `GCAP`/`VMAJ`/`VMIN`, and requires `OSS >= 1`.
2. Resets the link through `GCTL.CRST`, waits for codec presence in `STATESTS`, and initializes 256-entry CORB/RIRB rings in 128-byte-aligned physically contiguous DMA memory.
3. Discovers the AMD HDMI/DP codec (`1002:aa01`), powers the AFG and candidate pins to D0, enumerates digital output converters and HDMI/DP pins, and maps the DCN `Garnet,AudioEndpoint` index through `pin_nid / 2 - 1`.
4. Silences unselected pins and converters, configures the active converter format/stream tag/channel count (`SET_DIGI_CONVERT_1`), programs the AMD channel-slot and channel-allocation map (single-slot mode on rev3+ codecs, paired mode on older revisions) prior to stream enable, unmutes output amplifiers, and enables the pin output for 16-bit LPCM at 2/4/6/8 channels across 32 to 192 kHz.
5. Programs output stream descriptor `SDx` (`x = GCAP.ISS`) with an 8-entry BDL over the 192 KiB cyclic WC/UC PCM buffer (24 KiB periods) and starts `SDxCTL.RUN`.
6. Tracks `SDxLPIB` wraps on a 2 ms timer while running, updating both IORegistry telemetry and the seqlock-protected control page's ring-wrap zero timestamps (`zero_sample_time`, `zero_host_time`).

Before starting the HDA stream, `GarnetHDAU` sends `GarnetAudioRateRequest` to the sibling GPU's `AMDGarnetPrimaryFramebuffer` so DCN Azalia, DCCG audio DTO, AFMT FIFO power-up, IEC 60958 word length/rate, AFMT channel mask, and DP/HDMI ACR timing update in lockstep. In `--mode bootkc` builds, `Garnet.kext` late-binds `AMDGarnetPrimaryFramebuffer` and exposes full DP/HDMI audio through `GarnetHDAU` with direct `IOI2CInterface` probing for DDC volume and mute controls.

### Userspace PCM path

1. On the serial discovery queue, the plug-in opens `GarnetHDAUUserClient`, validates `garnet_hda_info`, and maps the 192 KiB PCM buffer read/write plus the control page read-only. HDA IOKit calls use a dedicated mutex separate from `g_state_lock` so DDC volume and mute updates never block on stream setup.
2. `StartIO` sends the display's nominal sample rate, even channel count (`2..8`), 16-bit sample depth, and `Garnet,AudioEndpoint` via `kGarnetHDASelStart`. `StopIO` quiesces the real-time writer and sends `kGarnetHDASelStop`. A second display attempting `StartIO` while the single stream is busy receives `kAudioHardwareNotRunningError`.
3. `DoIOOperation` zeroes any skipped overload gap, clips `Float32` samples to `S16_LE`, and writes at `mOutputTime.mSampleTime % buffer_frames` without digital attenuation; DDC `VCP 0x62`/`0x8D` controls hardware amplifier gain.
4. `kAudioDevicePropertyZeroTimeStampPeriod` reports the exact HDA ring length in frames (`12288..49152`), and `GetZeroTimeStamp` reads the seqlock control page's `SDxLPIB`-derived wrap anchor (`zero_sample_time`, `zero_host_time`, `generation`), falling back to the synthetic anchor only if a write is in flight.
5. `DoIOOperation` and `GetZeroTimeStamp` perform only bounded memory operations and atomic loads/stores with an in-flight guard that prevents teardown from unmapping memory mid-cycle.

## Building on macOS

Build and sign the HAL plug-in bundle with Apple Command Line Tools:

```bash
make -C src/garnet-display-audio bundle
```

Install the signed bundle and reload `coreaudiod`:

```bash
sudo cp -R /tmp/garnet-display-audio/GarnetDisplayAudio.driver /Library/Audio/Plug-Ins/HAL/
sudo chown -R root:wheel /Library/Audio/Plug-Ins/HAL/GarnetDisplayAudio.driver
sudo killall coreaudiod
```

## Offline host tests

The standalone state machine, volume/mute curves, coalescing debouncer, HPD fail-closed visibility, ELD fallback parser, and HDA float-to-S16/ring/seqlock helpers run on Linux or macOS under ASan and UBSan (plus linker-wrapped allocation trapping on Linux):

```bash
make -C src/garnet-display-audio host-test
```
