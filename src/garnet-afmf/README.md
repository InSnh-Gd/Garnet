# Garnet AFMF Implicit Vulkan Layer (`VK_LAYER_GARNET_afmf`)

Experimental optical-flow frame generation implicit Vulkan 1.4 layer for Garnet.

## Opt-In & Zero-Overhead Policy

- Disabled globally by default; never activates automatically for any application.
- Unlisted processes take a direct passthrough path in `vkCreateInstance` / `vkCreateDevice` with zero swapchain interception and zero GPU allocations.
- Activates only when:
  - The process is manually allowlisted with `experimentalAFMF: true` in `~/Library/Application Support/Garnet/app-profiles.json` (managed via `Garnet.app` or `garnetctl app-profile set <app> --afmf=on`), or
  - `GARNET_AFMF=1` is explicitly set in the process environment.
- `GARNET_AFMF=0` is a hard kill-switch (also wired into the implicit layer manifest's `disable_environment`). `WindowServer` is always excluded.

## Adaptive Guards & Pacing

When Adaptive Guard is enabled (`afmfStrict: true`, default; override with `GARNET_AFMF_STRICT=0` for debugging):

- Bypasses interpolation immediately on scene cuts, low optical-flow confidence, or rapid camera pans.
- Bypasses when smoothed base FPS drops below `35.0` FPS (to avoid added input latency).
- Bypasses when smoothed base FPS reaches `>= 92%` of the active display refresh rate.
- Requires consecutive stable frames (hysteresis) before re-engaging after a cut or dip.
- Computes half-period presentation timestamps (`t_prev + clamp(dt / 2, min_half, max_half)`) for `VK_EXT_present_timing` and reports frame indices to `VK_AMD_anti_lag` when available, failing open to standard present when either extension is absent.

## Staging & Build

macOS staging paths:

- Library: `/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libgarnet_afmf_layer.dylib`
- Implicit layer manifest (system): `/usr/local/share/vulkan/implicit_layer.d/garnet_afmf_layer.json`
- Implicit layer manifest (per-user): `~/.local/share/vulkan/implicit_layer.d/garnet_afmf_layer.json`

Build and offline verification:

```sh
make -C src/garnet-afmf shaders
make -C src/garnet-afmf BUILD="$TMPDIR/garnet-afmf" test
```
