# Garnet Display Audio HAL Plug-In (`GarnetDisplayAudio.driver`)

`GarnetDisplayAudio.driver` is a userspace macOS CoreAudio `AudioServerPlugIn` installed under `/Library/Audio/Plug-Ins/HAL/`. It exposes settable CoreAudio volume (`kAudioVolumeControlClassID`) and mute (`kAudioMuteControlClassID`) controls backed by DDC/CI (`VCP 0x62` Speaker Volume and `VCP 0x8D` Audio Mute) so macOS System Settings, Control Center, and F10-F12 volume keys can control external monitor built-in speakers without Accessibility permissions or Sealed System Volume changes.

## Fail-Closed Discovery and Opt-Out

Virtual audio devices are created only for external displays that advertise hardware speaker volume support (`speaker-volume` with `max > min` in `IODisplayParameters`, published by `GarnetDisplayParameterHandler` and backed by `GarnetI2CInterface`). Displays without DDC speaker volume support (TVs, KVMs, or panels without VCP `0x62`) are excluded.

Hotplug notifications (`kIOMatchedNotification` / `kIOTerminatedNotification` on `AppleDisplay`) reconcile the device list dynamically on a background serial dispatch queue and notify `coreaudiod` via `kAudioPlugInPropertyDeviceList`.

Proxy exposure fails closed to zero devices when any opt-out is set:

- Kernel boot arguments: `garnet-ddc=0` or `garnet-i2c=0`
- Environment variable: `GARNET_DISPLAY_AUDIO=0` (`0`, `false`, `off`, or `no`)
- Preference domain: `defaults write org.garnet.display-audio Disabled -bool true`

## Volume, Mute, and Coalescing Contract

CoreAudio volume and mute controls map onto monitor hardware state in `garnet_display_audio_core.{h,c}`:

- **Scalar, dB, and VCP `0x62` mapping**: CoreAudio `Float32` scalar `[0.0, 1.0]` maps linearly to `[-60.0 dB, 0.0 dB]` and rounds to the display's reported VCP `0x62` integer range `[vcp_min, vcp_max]` (such as `0..100`, `0..63`, or `0..255`). Every integer VCP step round-trips cleanly.
- **Mute (`VCP 0x8D`) and fallback (`VCP 0x62 = 0`)**: When the display advertises `audio-mute-and-screen-blank`, muting writes `VCP 0x8D = 0x01` and unmuting writes `VCP 0x8D = 0x02` (writing `0x62` first when volume changed while muted so monitors do not pop at the previous level). When `VCP 0x8D` is absent, muting writes `VCP 0x62 = 0` while preserving `restore_vcp`, and unmuting writes `VCP 0x62 = restore_vcp`.
- **Mute and zero-volume edges**: Raising volume while muted unmutes cleanly and updates the CoreAudio mute control. Dragging volume to `0.0` writes `VCP 0x62 = 0` without erasing `restore_vcp`; muting and unmuting from `0.0` restores the last audible level, while calling unmute when already unmuted leaves `0.0` unchanged.
- **Coalescing and backoff**: `SetPropertyData` updates cached state immediately and arms a background timer (`16 ms` burst coalesce window, `50 ms` minimum settle interval per VESA DDC/CI 1.1). Rapid F11/F12 key repeats and slider drags collapse to the latest target value without building a command queue. Three consecutive I2C/IOKit failures trip exponential backoff (`5 s` up to `120 s`), resetting on the next successful write or display replug.

## Pairing and Routing with `AppleGFXHDA` HDMI/DP Audio

Digital HDMI and DisplayPort audio endpoints driven by `AppleGFXHDA` (`Garnet,AudioEndpoint`, `Garnet,AudioRatesHz`, `Garnet,AudioChannelsMax`) carry fixed-gain digital LPCM streams without a settable CoreAudio hardware volume control. `GarnetDisplayAudio.driver` is designed to pair cleanly with `AppleGFXHDA` without introducing software gain scaling or sample-rate conversion:

1. **Sample-rate and channel metadata passthrough**: On discovery, each proxy device reads `Garnet,AudioRatesHz`, `Garnet,AudioChannelsMax`, `Garnet,AudioEndpoint`, and transport type (`DisplayPort` or `HDMI`) from its ancestor `IOFramebuffer` so its nominal sample rate and available `Float32` LPCM formats match the paired HDMI/DP sink (`44.1 / 48 / 96 / 192 kHz`, `2..8` channels).
2. **No PCM attenuation**: Because attenuation happens in the monitor's hardware amplifier via `VCP 0x62` / `0x8D`, `DoIOOperation` never multiplies or scales PCM samples, preserving full digital headroom.
3. **Zero-resampling routing modes**:
   - **Aggregate / Multi-Output Device (clocked by `AppleGFXHDA`)**: Pair the `AppleGFXHDA` HDMI/DP output (clock master and PCM sink) with the `GarnetDisplayAudio` proxy device (volume and mute controls). Audio flows directly to `AppleGFXHDA` at hardware clock rate with no extra hop.
   - **Direct Proxy Pass-Through (bounded lock-free ring)**: When selected directly as output, `DoIOOperation(kAudioServerPlugInIOOperationWriteMix)` copies interleaved `Float32` frames into a pre-allocated, power-of-two, lock-free SPSC ring (`garnet_audio_rt_ring`, `4096` frames) at the matching nominal sample rate. A companion `AudioDeviceIOProc` on the paired `AppleGFXHDA` output drains the ring 1:1 with no resampling, zero-filling on underrun and counting dropped frames on overrun.
4. **Real-time thread safety**: `DoIOOperation`, `GetZeroTimeStamp`, and `WillDoIOOperation` never acquire locks, never allocate heap memory, and never perform IOKit or I2C I/O. All IOKit and DDC/CI traffic runs asynchronously on a dedicated serial dispatch queue.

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

## Offline Host Tests

The pure C11 state machine, volume/mute curves, coalescing debouncer, HPD fail-closed visibility, and zero-allocation lock-free ring buffer run on Linux or macOS under ASan and UBSan (plus linker-wrapped allocation trapping on Linux):

```bash
make -C src/garnet-display-audio host-test
```
