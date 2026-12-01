# Garnet FX provider ABI

`garnet_fx_provider.h` defines a C ABI for native providers. Build a shared
library for the application's architecture and export `garnet_fx_provider_init`.
The provider runs in the application process. Load only trusted libraries;
the ABI handshake is not a sandbox or code-signature check. The loader accepts
an absolute regular-file path in `GARNET_FSR4_PROVIDER_PATH` and rejects root
and set-ID processes. MetalFX routing is responsible for skipping WindowServer
and non-Garnet devices before calling it.

With `GARNET_METALFX_BACKEND=auto` (default) or `fsr4`, Garnet tries the
provider for temporal upscaling and frame interpolation on devices with enabled
FP8 matrix support. An absent provider or a refused effect falls back to built-in
MIT FSR 3.1.4 when its Vulkan requirements are met. The denoised scaler remains
unavailable (G3).

### ABI v2 & Backwards-Compatible v2 -> v1 Handshake

`GARNET_FX_PROVIDER_ABI_VERSION` is `2u` (`GARNET_FX_PROVIDER_ABI_VERSION_2`).
All ABI v1 fields remain at identical leading byte offsets in
`garnet_fx_vk_host_t`, `garnet_fx_effect_desc_t`, `garnet_fx_frame_t`, and
`garnet_fx_provider_t`. ABI v2 appends:

- `garnet_fx_vk_host_t`: `vk_api_version`, subgroup size bounds, ground-truth
  enabled `host_features` (`GARNET_FX_HOST_PROFILE_RDNA4_FSR41_FP8`),
  `max_push_descriptors`, and optional host `log_message` callback.
- `garnet_fx_effect_desc_t`: `struct_size`, `effect_flags`, `color_transfer`,
  `quality_hint`, `exposure_format`, `min_input_scale`/`max_input_scale`, and
  `paired_upscaler_effect` for `MTLFXFrameInterpolatorDescriptor.scaler`.
- `garnet_fx_frame_t`: `struct_size`, `dispatch_flags`, monotonic `frame_id`,
  camera scalars (`near_plane`, `far_plane`, `vertical_fov_radians`,
  `aspect_ratio`, `view_space_to_meters`), sharpening parameters, and
  `interpolation_rect`.
- `garnet_fx_provider_t`: `provider_capabilities` (`GARNET_FX_PROV_CAP_*`),
  `provider_version_id`, `provider_name`, and optional `configure()` hook.

The loader (`garnet_fx_loader.c`) first offers ABI v2; if a legacy v1 provider
returns `VK_ERROR_INCOMPATIBLE_DRIVER` or `VK_ERROR_INITIALIZATION_FAILED`, the
loader retries once with v1 headers (`GARNET_FX_VK_HOST_V1_SIZE` /
`GARNET_FX_PROVIDER_V1_SIZE`) and zeroes the v2 tail fields. Both
`get_instance_proc_addr` and `get_device_proc_addr` are mandatory.

The host initializes both ABI headers with the requested version and structure
size. The provider first checks those headers, then fills `out` and returns
`VK_SUCCESS` if it supports the host. Unimplemented effects leave both their
create and encode pointers null. A provider offering any effect supplies
`destroy`. Initialization does not allocate persistent per-effect state;
the create/destroy pair owns it.

The host's Vulkan handles, proc-address functions, and enabled cooperative
matrix tuples are borrowed and remain valid until all effects are destroyed.
Use the host's proc-address functions, not a separately loaded Vulkan ICD.
An encode records work into the supplied command buffer. It does not submit,
wait on, reset, or end the command buffer. Input and output layouts are supplied
with the images and must be preserved at the end of the encode. Optional images
use `VK_NULL_HANDLE`, optional formats use `VK_FORMAT_UNDEFINED`, and transforms
are column-major. The host retains image backing and the effect until the
recorded work is no longer in use.

The host supplies a zero-initialized `garnet_fx_submission_t` on each encode.
If the provider allocates resources used by that recording, it returns their
cleanup callback and context there, including on failure after partial
recording. The host calls the callback once after completion or safe discard,
never while recorded work may still be executing. Keep the library loaded
until every submission callback and effect destructor has returned.

`make -C src/garnet-fx/tests test` uses real fixture libraries to verify the
handshake and negative paths. Run as an ordinary user with current Vulkan
headers on the include path. `make -C src/garnet-fx/tests shaders` assembles
and validates the E4M3, E5M2, BF16, and FP16 reference shaders. Each workgroup
uses one subgroup to compute a row-major product with FP32 accumulation.

Build the standalone Vulkan test and provider with `make -C src/garnet-fx/tests
BUILD="$BUILD" wmma` (`BUILD` must be absolute). To use an existing RADV ICD,
run as an ordinary user on a system exposing one Vulkan physical device:

```sh
for format in e4m3 e5m2 bf16 f16; do
    "$BUILD/test-wmma" "$RADV_ICD_LIBRARY" "$BUILD" "$format" || exit
done
```

The test records through the provider ABI, submits from the caller, compares
each result against a CPU reference, and reports the dispatch time and effective
throughput. For a software smoke test, use `host-f16` with Lavapipe selected as
the only ICD. That mode uses 8-by-8 matrices and does not test RDNA4 hardware
or MetalFX routing.

The `hlsl-effects` target accepts `FSR3_EFFECT_MODE=framegen-composited` to
check a presentation image containing UI against its UI-free color source.
`FSR3_EFFECT_MODE=upscale-moving` checks convergence over 16 moving frames and
reports PSNR for both FSR and jitter-corrected bilinear. Use
`FSR3_EFFECT_MODE=upscale-moving-quality` to require FSR to beat bilinear.
